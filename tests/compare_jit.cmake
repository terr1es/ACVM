# Runs one Axiom program three ways -- interpreted, then with each compilation tier -- and
# fails unless all three agree on stdout, stderr and exit status.
#
# This is the check that holds the lowering to its contract. An encoder bug produces code
# that runs and computes something slightly different; nothing about the program's source
# would reveal it, and no unit test of a single instruction would catch it either. Running
# the whole program every way is the only test that covers "compiling a function did not
# change what the program means".
#
# ── why the aggressive tier is compared here rather than in its own script ──
#
# A tier-2 pass is allowed to make the program faster and is not allowed to make it
# different. That is exactly the property this file already tested for tier 1, so a second
# copy of it would be one more place to forget. Comparing all three at once also catches the
# failure the pairwise check cannot see: both tiers agreeing with each other and both
# disagreeing with the interpreter, which is what a shared lowering bug looks like.
#
#     cmake -DACVM=<acvm> -DSOURCE=<file.ax> [-DARGS=a,b] -P compare_jit.cmake

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE)
    message(FATAL_ERROR "compare_jit.cmake needs -DACVM=<path> and -DSOURCE=<path>")
endif()

#  `-DARGS=--max-depth,8` is one string on the command line, and `${ARGS}` inside a COMMAND is
#  expanded as a CMake *list* -- which splits on semicolons, not commas. So the documented form
#  used to arrive as a single argument and the compiler said `unknown option '--max-depth,8'`.
#  A semicolon form cannot be passed through `add_test` without escaping, so the comma is
#  translated here, which is what the usage line above has always promised.
if(DEFINED ARGS)
    string(REPLACE "," ";" ARGS "${ARGS}")
endif()

execute_process(
    COMMAND "${ACVM}" run "${SOURCE}" -O2 ${ARGS}
    RESULT_VARIABLE interpretedRc
    OUTPUT_VARIABLE interpretedOut
    ERROR_VARIABLE interpretedErr)

# Agreeing is not the same as passing, and this is the gap that made every assertion in
# these tests decorative. A program whose checks all fail exits non-zero *in every mode*,
# so the runs agree perfectly and the comparisons below are satisfied. Test programs are
# expected to succeed, so a non-zero status is a failure of the test regardless of whether
# the JIT reproduced it faithfully.
#
# -DEXPECT_RC overrides this for a test that is meant to fail.
if(DEFINED EXPECT_RC)
    set(expectedRc "${EXPECT_RC}")
else()
    set(expectedRc 0)
endif()
if(NOT interpretedRc EQUAL expectedRc)
    message(FATAL_ERROR
        "${SOURCE}: the interpreter exited ${interpretedRc}, expected ${expectedRc}.\n"
        "The program failed on its own terms -- a failing check, a trap, or a bad exit -- "
        "so there is nothing for the JIT comparison to prove. stderr:\n${interpretedErr}")
endif()

# Agreeing on a failure is weaker than it looks. Two tiers can both be wrong in the same way --
# and one of them did: a program that recursed past a lowered `-mxm` budget was told it "touched
# more than 4 MB of memory" by both tiers, because the stack bound had not moved with the budget.
# The comparison below was satisfied, and the test passed while asserting nothing.
#
# -DEXPECT_ERR_CONTAINS=<substring> pins *which* failure, so a test that exists to prove one
# limit can no longer be satisfied by a different limit firing.
if(DEFINED EXPECT_ERR_CONTAINS)
    string(FIND "${interpretedErr}" "${EXPECT_ERR_CONTAINS}" errMatch)
    if(errMatch EQUAL -1)
        message(FATAL_ERROR
            "${SOURCE}: stderr does not contain '${EXPECT_ERR_CONTAINS}', so this test is not "
            "exercising the failure it was written for. stderr:\n${interpretedErr}")
    endif()
endif()

set(tiers "c1:--jit-c1" "c2:--jit-c2")

foreach(tier IN LISTS tiers)
    string(FIND "${tier}" ":" colon)
    string(SUBSTRING "${tier}" 0 ${colon} tierName)
    math(EXPR afterColon "${colon} + 1")
    string(SUBSTRING "${tier}" ${afterColon} -1 tierFlag)

    execute_process(
        COMMAND "${ACVM}" run "${SOURCE}" -O2 ${tierFlag} ${ARGS}
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)

    if(NOT rc EQUAL interpretedRc)
        message(FATAL_ERROR
            "${SOURCE}: exit status differs -- interpreted ${interpretedRc}, ${tierName} ${rc}\n"
            "interpreted stderr:\n${interpretedErr}\n${tierName} stderr:\n${err}")
    endif()

    if(NOT out STREQUAL interpretedOut)
        message(FATAL_ERROR
            "${SOURCE}: output differs between the interpreter and ${tierName}.\n"
            "--- interpreted ---\n${interpretedOut}\n--- ${tierName} ---\n${out}")
    endif()

    #  stderr is compared too, and that is a separate claim: the trap message and the
    #  refusal report both go there. A compiled run that traps with different wording reads
    #  to the user as a different failure.
    if(NOT err STREQUAL interpretedErr)
        message(FATAL_ERROR
            "${SOURCE}: stderr differs between the interpreter and ${tierName}.\n"
            "--- interpreted ---\n${interpretedErr}\n--- ${tierName} ---\n${err}")
    endif()
endforeach()

# A program where everything is refused also agrees with the interpreter, so the checks
# above can pass without compiling a single function. Callers that care -- a test written
# specifically to exercise the compiled path -- pass -DEXPECT_COMPILED=<min> and the run
# fails unless at least that many functions were compiled *at each tier*.
#
# The count is required of tier 2 as well, not just tier 1: an aggressive pass that quietly
# dropped functions back to the interpreter would still produce the right answer and would
# still be a regression. Requiring it makes the tier's own claim -- "it compiles at least as
# much as the tier below" -- an assertion instead of a hope.
if(DEFINED EXPECT_COMPILED)
    execute_process(
        COMMAND "${ACVM}" run "${SOURCE}" -O2 --jit-c1 --stats ${ARGS}
        RESULT_VARIABLE statsRc
        OUTPUT_QUIET
        ERROR_VARIABLE statsErr)
    if(NOT statsRc EQUAL interpretedRc)
        message(FATAL_ERROR "${SOURCE}: the c1 --stats run exited ${statsRc}.\n${statsErr}")
    endif()

    string(REGEX MATCH "jit: ([0-9]+) compiled" compiledMatch "${statsErr}")
    set(compiledCount "${CMAKE_MATCH_1}")
    if(NOT compiledCount)
        message(FATAL_ERROR
            "${SOURCE}: could not read the compiled count from --stats.\n${statsErr}")
    endif()
    if(compiledCount LESS EXPECT_COMPILED)
        message(FATAL_ERROR
            "${SOURCE}: only ${compiledCount} function(s) were compiled at c1, expected at "
            "least ${EXPECT_COMPILED}.\nThe test would have passed without exercising "
            "compiled code. Refusals:\n${statsErr}")
    endif()

    execute_process(
        COMMAND "${ACVM}" run "${SOURCE}" -O2 --jit-c2 --stats ${ARGS}
        RESULT_VARIABLE statsRc2
        OUTPUT_QUIET
        ERROR_VARIABLE statsErr2)
    if(NOT statsRc2 EQUAL interpretedRc)
        message(FATAL_ERROR "${SOURCE}: the c2 --stats run exited ${statsRc2}.\n${statsErr2}")
    endif()

    string(REGEX MATCH "jit: ([0-9]+) compiled" compiledMatch2 "${statsErr2}")
    set(compiledCount2 "${CMAKE_MATCH_1}")
    if(NOT compiledCount2)
        message(FATAL_ERROR
            "${SOURCE}: could not read the compiled count from --stats at c2.\n${statsErr2}")
    endif()
    if(compiledCount2 LESS compiledCount)
        message(FATAL_ERROR
            "${SOURCE}: c2 compiled ${compiledCount2} function(s) where c1 compiled "
            "${compiledCount}.\nA tier that compiles less than the one below it is not "
            "aggressive; it is tier 1 with extra work. Refusals:\n${statsErr2}")
    endif()
endif()

message(STATUS "${SOURCE}: the interpreter and both tiers agree")
