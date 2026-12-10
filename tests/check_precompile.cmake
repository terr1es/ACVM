# Verifies that `--jit-precompile` builds the reachable set, and says so when it cannot.
#
# The pass has two ways to be wrong, and they pull in opposite directions:
#
#   * build too much. The first version walked every function; on `b_hashmap` that was 91
#     bodies against the 5 the lazy policy builds, and 86 never-called `stdlib` functions in
#     the instruction cache made the program twice as slow. `precompile_check.ax` has five
#     functions and four are reachable, so the count is the assertion.
#
#   * build too little and stay quiet. A `CALL_INDIRECT` names no callee, so a program that
#     calls through function values can run a function the walk never visited. The flag
#     promises "no compilation during the run", and a silent miss breaks that promise while
#     looking like success. `precompile_indirect.ax` checks that the miss is reported.
#
#   cmake -DACVM=... -DREACHABLE=... -DINDIRECT=... -P check_precompile.cmake

if(NOT DEFINED ACVM OR NOT DEFINED REACHABLE OR NOT DEFINED INDIRECT)
    message(FATAL_ERROR "check_precompile.cmake needs -DACVM, -DREACHABLE and -DINDIRECT")
endif()

function(run_precompiled source out_var err_var status_var)
    execute_process(
        COMMAND "${ACVM}" run "${source}" -O2 --jit-c2 --jit-precompile --stats
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        RESULT_VARIABLE status)
    set(${out_var} "${out}" PARENT_SCOPE)
    set(${err_var} "${err}" PARENT_SCOPE)
    set(${status_var} "${status}" PARENT_SCOPE)
endfunction()

# ── the reachable case ────────────────────────────────────────────────────────────────────
run_precompiled("${REACHABLE}" out err status)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "precompile_check.ax failed (exit ${status}); stderr:\n${err}")
endif()

#  `neverCalled` is the fifth function and nothing calls it. Four is the whole assertion: five
#  means the pass is back to walking the table, fewer means it lost a callee.
if(NOT err MATCHES "precompiled 4 of 5")
    message(FATAL_ERROR
        "expected 'precompiled 4 of 5' -- four reachable functions out of five -- got:\n${err}")
endif()

#  The number the flag exists for. A non-zero here means a function that will run was left
#  unbuilt and compiled during the run, which is the stall the flag was asked to move.
if(NOT err MATCHES "\\(4 before the run, 0 during\\)")
    message(FATAL_ERROR
        "the run compiled a function the precompile pass should have built:\n${err}")
endif()

if(NOT out MATCHES "25")
    message(FATAL_ERROR "wrong answer from the precompiled program; stdout:\n${out}")
endif()

# ── the case it cannot answer ────────────────────────────────────────────────────────────
run_precompiled("${INDIRECT}" out err status)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "precompile_indirect.ax failed (exit ${status}); stderr:\n${err}")
endif()

#  `twice` is passed as a value, never called by name, so the walk cannot reach it. Two of
#  three is correct -- and if this ever reports three, the pass has started guessing, which is
#  the static-policy mistake this file's header records.
if(NOT err MATCHES "precompiled 2 of 3")
    message(FATAL_ERROR
        "expected 'precompiled 2 of 3' -- a function reached only through a value cannot be "
        "found -- got:\n${err}")
endif()

#  The promise has to be withdrawn out loud. Silently compiling one function during the run
#  is exactly the failure mode the flag claims to prevent.
if(NOT err MATCHES "calls through function values")
    message(FATAL_ERROR
        "a CALL_INDIRECT means the walk is incomplete and the pass did not say so:\n${err}")
endif()

if(NOT err MATCHES "\\(2 before the run, 1 during\\)")
    message(FATAL_ERROR "expected the missed function to compile at its first call:\n${err}")
endif()

if(NOT out MATCHES "10")
    message(FATAL_ERROR "wrong answer from the indirect program; stdout:\n${out}")
endif()
