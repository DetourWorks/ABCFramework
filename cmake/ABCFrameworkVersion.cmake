include_guard(GLOBAL)

# Resolves ABCFramework's own source/release version from (in priority order):
#   1. Explicit -DABC_FRAMEWORK_VERSION=... cache/CLI argument (e.g. from CI tag)
#   2. Nearest Git tag matching v* (via git describe --tags --match "v*")
#   3. Fallback 0.0.0 when built from an untagged or detached source archive
#
# This version describes ABCFramework itself (for CMake project(), CI, and GitHub
# Releases) and is intentionally NOT injected into downstream product runtime or
# SDK version macros.
function(abc_resolve_framework_version project_version_out full_version_out)
    set(_abc_raw "${ABC_FRAMEWORK_VERSION}")
    if(NOT _abc_raw AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
        find_package(Git QUIET)
        if(Git_FOUND)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v*" --abbrev=0
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                RESULT_VARIABLE _abc_git_rc
                OUTPUT_VARIABLE _abc_git_tag
                ERROR_QUIET
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(_abc_git_rc EQUAL 0 AND _abc_git_tag)
                set(_abc_raw "${_abc_git_tag}")
            endif()
        endif()
    endif()
    if(NOT _abc_raw)
        set(_abc_raw "0.0.0")
    endif()
    if(NOT _abc_raw MATCHES "^v?([0-9]+\\.[0-9]+\\.[0-9]+)([-+][0-9A-Za-z.+-]+)?$")
        message(FATAL_ERROR
            "ABC_FRAMEWORK_VERSION must match vMAJOR.MINOR.PATCH or MAJOR.MINOR.PATCH: ${_abc_raw}")
    endif()
    set(${project_version_out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    set(${full_version_out} "${CMAKE_MATCH_1}${CMAKE_MATCH_2}" PARENT_SCOPE)
endfunction()
