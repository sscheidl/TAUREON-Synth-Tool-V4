# Fails when installed engine headers changed without a package version increase.
#
#   cmake -DREPO=<checkout> -DHEAD_REF=<commit> -DBASE_REF=<default branch ref>
#         -P tools/CheckEngineHeaderVersion.cmake
#
# Headers under include/taureon/ that differ between HEAD_REF and its merge base with
# BASE_REF require TAUREON_MIDI_ENGINE_VERSION in src/CMakeLists.txt at HEAD_REF to be
# greater than at BASE_REF. Comparing against the default branch, not a stacked PR's
# base, lets PRs that are meant to land together share one new version; once one of
# them is merged, the next one that changes headers needs its own increase.
cmake_minimum_required(VERSION 3.25)

foreach(required REPO HEAD_REF BASE_REF)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "CheckEngineHeaderVersion: ${required} is required")
    endif()
endforeach()
find_package(Git REQUIRED)

function(run_git out_var)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${REPO}" ${ARGN}
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "CheckEngineHeaderVersion: git ${ARGN} failed: ${error}")
    endif()
    set(${out_var} "${output}" PARENT_SCOPE)
endfunction()

function(engine_version out_var ref)
    run_git(content show "${ref}:src/CMakeLists.txt")
    if(NOT content MATCHES "set\\(TAUREON_MIDI_ENGINE_VERSION ([0-9]+\\.[0-9]+\\.[0-9]+)\\)")
        message(FATAL_ERROR "CheckEngineHeaderVersion: no TAUREON_MIDI_ENGINE_VERSION at ${ref}")
    endif()
    set(${out_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

run_git(merge_base merge-base "${BASE_REF}" "${HEAD_REF}")
run_git(changed diff --name-only "${merge_base}" "${HEAD_REF}" -- include/taureon)
if(changed STREQUAL "")
    message(STATUS "Installed engine headers unchanged against ${BASE_REF}")
    return()
endif()

engine_version(base_version "${BASE_REF}")
engine_version(head_version "${HEAD_REF}")
string(REPLACE "\n" "\n  " changed_list "${changed}")
if(NOT head_version VERSION_GREATER base_version)
    message(FATAL_ERROR
        "Installed engine headers changed, but the package version did not increase "
        "(${BASE_REF}: ${base_version}, ${HEAD_REF}: ${head_version}). Raise "
        "TAUREON_MIDI_ENGINE_VERSION in src/CMakeLists.txt (see docs/engine/REUSE.md). "
        "Changed headers:\n  ${changed_list}")
endif()
message(STATUS "Installed engine headers changed; package version ${base_version} -> ${head_version}")
