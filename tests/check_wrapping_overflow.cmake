# Checks that signed overflow outside a `wrapping` block still traps.
#
#     cmake -DACVM=... -DSOURCE=... -P check_wrapping_overflow.cmake
#
# The interesting failure is the silent one: if the wrapping leaked out of its region, this
# program would print -128 and exit 0, which looks like a correct answer.

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE)
    message(FATAL_ERROR "check_wrapping_overflow.cmake needs -DACVM=<path> and -DSOURCE=<file.ax>")
endif()

execute_process(
    COMMAND "${ACVM}" run "${SOURCE}"
    OUTPUT_VARIABLE out
    ERROR_VARIABLE errors
    RESULT_VARIABLE status)

if(status EQUAL 0)
    message(FATAL_ERROR "signed overflow outside 'wrapping' must trap, but the program exited 0; stdout was:/n${out}")
endif()

if(NOT errors MATCHES "integer overflow")
    message(FATAL_ERROR "the trap must name the overflow; stderr was:/n${errors}")
endif()

if(NOT errors MATCHES "in 'main'")
    message(FATAL_ERROR "the trap must name the function; stderr was:/n${errors}")
endif()

# The line before it ran, so the trap happened where written.
if(NOT out MATCHES "before overflow")
    message(FATAL_ERROR "the statement before the overflow is missing; stdout was:/n${out}")
endif()

# And the wrapped value never appeared.
if(out MATCHES "-128")
    message(FATAL_ERROR "the program computed the wrapped value outside a wrapping block; stdout was:/n${out}")
endif()
