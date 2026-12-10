# Asserts what `import "name"` says when it finds nothing.
#
# A quoted import is a *path*; `import (io)` is a *module name*. Two different searches, and
# the failure of the first looks identical whichever one the reader meant:
#
#   * `io` is a standard library module, so the fix is to drop the quotes;
#   * `sibling` is a file in the same directory, so the fix is to add `.ax`;
#   * `nosuchthing` is neither, and guessing would be worse than saying nothing.
#
# This exists because the literal message alone -- "looked for './io'" -- was reported as
# "import does not work outside a directory that has stdlib", which describes a search-path
# bug. It is not one, and a reader who believes it will go looking in the wrong place.
#
#     cmake -DACVM=<acvm> -DSOURCE_DIR=<tests/import_errors> -P check_import_errors.cmake

if(NOT DEFINED ACVM OR NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "check_import_errors.cmake needs -DACVM=<path> and -DSOURCE_DIR=<path>")
endif()

# Absolute, because every command below runs with WORKING_DIRECTORY set to the source
# directory -- a relative `-DACVM=build/bin/acvm` would then be resolved against that
# directory and not found. `add_test` passes `$<TARGET_FILE:acvm>`, which is already
# absolute, so this only matters when the script is run by hand.
get_filename_component(ACVM "${ACVM}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")

# Runs `check` on one file and asserts the combined output contains `must_contain`.
# `must_not_contain` defaults to empty, which every message trivially satisfies.
function(expect_message file must_contain must_not_contain)
    execute_process(
        COMMAND "${ACVM}" check "${SOURCE_DIR}/${file}"
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        WORKING_DIRECTORY "${SOURCE_DIR}")

    if(rc EQUAL 0)
        message(FATAL_ERROR "${file}: expected the compiler to reject it, but it succeeded")
    endif()

    set(combined "${out}\n${err}")
    string(FIND "${combined}" "${must_contain}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR
            "${file}: expected a message containing \"${must_contain}\", got:\n${combined}")
    endif()

    if(NOT must_not_contain STREQUAL "")
        string(FIND "${combined}" "${must_not_contain}" unexpected)
        if(NOT unexpected EQUAL -1)
            message(FATAL_ERROR
                "${file}: did not expect \"${must_not_contain}\", got:\n${combined}")
        endif()
    endif()
endfunction()

# A module name, quoted. Suggest dropping the quotes.
expect_message(quoted_module.ax
    "write import (io) without quotes" "")

# A sibling file, named without its extension. Suggest the extension, and *not* the
# module form -- the file is the more specific intent of the two.
expect_message(quoted_file.ax
    "write import \"sibling.ax\" to include the extension"
    "without quotes to search")

# Neither. No suggestion at all: `help:` would be a guess.
expect_message(missing.ax
    "cannot find module 'nosuchthing'" "help:")

message(STATUS
    "${SOURCE_DIR}: a quoted import that finds nothing says which of the two searches failed")
