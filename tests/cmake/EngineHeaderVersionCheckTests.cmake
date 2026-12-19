# Exercises tools/CheckEngineHeaderVersion.cmake against a throwaway git repository.
cmake_minimum_required(VERSION 3.25)
find_package(Git REQUIRED)
file(TO_CMAKE_PATH "${TAUREON_SOURCE_ROOT}" TAUREON_SOURCE_ROOT)
file(TO_CMAKE_PATH "${TAUREON_TEST_ROOT}" TAUREON_TEST_ROOT)
set(repo "${TAUREON_TEST_ROOT}/repo")
file(REMOVE_RECURSE "${repo}")
file(MAKE_DIRECTORY "${repo}/include/taureon/core" "${repo}/src" "${repo}/docs")

function(git)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${repo}" ${ARGN}
                    RESULT_VARIABLE result OUTPUT_QUIET ERROR_VARIABLE error)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "git ${ARGN} failed: ${error}")
    endif()
endfunction()

function(write_version version)
    file(WRITE "${repo}/src/CMakeLists.txt" "set(TAUREON_MIDI_ENGINE_VERSION ${version})\n")
endfunction()

function(expect_check ref expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -DREPO=${repo} -DHEAD_REF=${ref} -DBASE_REF=main
                            -P "${TAUREON_SOURCE_ROOT}/tools/CheckEngineHeaderVersion.cmake"
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(expected STREQUAL "pass" AND NOT result EQUAL 0)
        message(FATAL_ERROR "${ref} should pass the check:\n${output}${error}")
    endif()
    if(expected STREQUAL "fail" AND result EQUAL 0)
        message(FATAL_ERROR "${ref} should fail the check:\n${output}${error}")
    endif()
    if(expected STREQUAL "fail" AND NOT error MATCHES "include/taureon/core/Api.hpp")
        message(FATAL_ERROR "${ref} failed without naming the changed header:\n${error}")
    endif()
endfunction()

git(init -q -b main)
git(config user.email check@example.invalid)
git(config user.name "Version check test")
git(config commit.gpgsign false)
file(WRITE "${repo}/include/taureon/core/Api.hpp" "int api();\n")
write_version(0.3.0)
git(add -A)
git(commit -q -m base)

# A header change without a version increase fails.
git(checkout -q -b header-only)
file(APPEND "${repo}/include/taureon/core/Api.hpp" "int more();\n")
git(commit -q -am header)
expect_check(header-only fail)

# The same change with an increase passes; a decrease does not count.
git(checkout -q -b header-and-version)
write_version(0.4.0)
git(commit -q -am version)
expect_check(header-and-version pass)
git(checkout -q -b header-and-lower-version)
write_version(0.2.9)
git(commit -q -am lower)
expect_check(header-and-lower-version fail)

# Changes outside the installed headers need no increase.
git(checkout -q main)
git(checkout -q -b docs-only)
file(WRITE "${repo}/docs/notes.md" "notes\n")
git(add -A)
git(commit -q -m docs)
expect_check(docs-only pass)

# A PR stacked on header-and-version shares its new version against main.
git(checkout -q header-and-version)
git(checkout -q -b stacked)
file(APPEND "${repo}/include/taureon/core/Api.hpp" "int stacked();\n")
git(commit -q -am stacked)
expect_check(stacked pass)

# Once the version is on main, a later header change needs another increase.
git(checkout -q main)
git(merge -q --ff-only header-and-version)
git(checkout -q -b after-merge)
file(APPEND "${repo}/include/taureon/core/Api.hpp" "int later();\n")
git(commit -q -am later)
expect_check(after-merge fail)
