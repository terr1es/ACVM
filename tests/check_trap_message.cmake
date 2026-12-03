# Checks that `trap("...")` reports the caller's message.
#
# A trap ends the program, so this cannot be an ordinary check with assertions: the run has to
# fail, and the thing under test is the text it failed with.
#
#     cmake -DACVM=... -DSOURCE=... -P check_trap_message.cmake

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE)
    message(FATAL_ERROR "check_trap_message.cmake needs -DACVM=<path> and -DSOURCE=<file.ax>")
endif()

execute_process(
    COMMAND "${ACVM}" run "${SOURCE}"
    OUTPUT_VARIABLE out
    ERROR_VARIABLE errors
    RESULT_VARIABLE status)

if(status EQUAL 0)
    message(FATAL_ERROR "the program was expected to trap, but it exited 0")
endif()

#  The message, and where it came from. The function name is part of the contract: without it
#  a message such as "index beyond 2" cannot be located in a program with several traps.
if(NOT errors MATCHES "index beyond 2")
    message(FATAL_ERROR "the caller's message did not reach stderr; got:\n${errors}")
endif()
if(NOT errors MATCHES "in 'failWithMessage'")
    message(FATAL_ERROR "the trap message must name the function it came from; got:\n${errors}")
endif()

#  The message replaces the kind rather than being appended to it: "explicit trap():
#  index beyond 2" would be two half messages.
if(errors MATCHES "explicit trap")
    message(FATAL_ERROR "a message-carrying trap must not also print the trap kind; got:\n${errors}")
endif()

#  The two successful calls before it ran, so the trap happened where written and not before.
if(NOT out MATCHES "0[\r\n]+1[\r\n]+")
    message(FATAL_ERROR "the lines before the trap are missing; stdout was:\n${out}")
endif()
