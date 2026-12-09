# Requires that the JIT actually compiled the functions in `jit_lowering_check.ax`.
#
# A refused function is not a wrong answer -- the interpreter is correct -- so `jit_lowering_check`
# passes either way. What it cannot see is that `sieve`-shaped code lost an order of magnitude:
# 964 ms interpreted against 83 ms compiled, with every test green. This is the other half.
#
#   cmake -DACVM=... -DSOURCE=... -P check_jit_lowering.cmake

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE)
    message(FATAL_ERROR "check_jit_lowering.cmake needs -DACVM=<path> and -DSOURCE=<file.ax>")
endif()

# `ACVM_JIT_DEBUG=1` makes the compiler report every decision on stderr. It is the only
# observable of "this function was compiled", and it is a debug switch rather than a metric --
# a `--stats` summary keeps only the first refusal, which cannot answer "was this one compiled".
execute_process(
    COMMAND "${ACVM}" run "${SOURCE}" --jit
    OUTPUT_VARIABLE out
    ERROR_VARIABLE errors
    RESULT_VARIABLE status
    ENVIRONMENT "ACVM_JIT_DEBUG=1")

if(NOT status EQUAL 0)
    message(FATAL_ERROR "the program failed under --jit (exit ${status}); stderr:\n${errors}")
endif()

#  The paged fallback has no stable host address for anything, so `LOAD_GLOBAL` and the inline
#  call sequence are unavailable there and functions are legitimately refused. That mode is
#  selected deliberately to test the fallback, and holding it to the same coverage would be
#  testing the wrong thing.
if(DEFINED ENV{ACVM_FORCE_PAGED_MEMORY})
    message(STATUS "paged memory: skipping the coverage requirements")
    return()
endif()

#  Each of these is a construct that used to refuse its whole function. The name in the report
#  is the mangled one where the function is generic; these are not.
set(required allocFirst convertInLoop floatInLoop fib isEven isOdd indexedLoop tailA tailB tailC)
foreach(name IN LISTS required)
    if(NOT errors MATCHES "jit: ${name} +compiled")
        message(FATAL_ERROR
            "'${name}' was not compiled -- the construct it exercises became a hand-off "
            "point, which costs the whole function. Full report:\n${errors}")
    endif()
endforeach()

#  And none of them may be refused. The scope is the list above rather than "anything
#  refused": this program imports `test`, whose helpers start with a `CONCAT` and are refused
#  on purpose -- they run a few times and are not worth compiling. A blanket rule would make
#  this test about the test harness rather than about the JIT.
foreach(name IN LISTS required)
    if(errors MATCHES "jit: ${name} +refused")
        message(FATAL_ERROR
            "'${name}' was refused; the construct it exercises is no longer lowerable. "
            "Full report://n${errors}")
    endif()
endforeach()

#  The program's own assertions still have to pass, since it ran.
if(NOT out MATCHES "failed")
    message(FATAL_ERROR "the program did not report a result; stdout was:\n${out}")
endif()
if(out MATCHES "[1-9][0-9]* failed")
    message(FATAL_ERROR "the program's own checks failed; stdout was:\n${out}")
endif()
