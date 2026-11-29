# Sunshine-NOAH: build selected third-party sources from patched copies.
#
# The submodules stay pristine. At configure time the original file is copied into the
# build tree, the patch is applied to the copy with `git apply`, and the target compiles
# the copy instead of the original. See noah/patches/README.md.

find_package(Git REQUIRED)

# noah_patch_target_source(<target> <source> <patch>)
#
# Replace <source> (an absolute path, listed exactly once in <target>'s SOURCES) with a
# copy patched by <patch>. Configure fails if the patch no longer applies. Re-running
# configure is idempotent: the copy is rebuilt from the original every time and only
# replaces the compiled file when its contents change.
function(noah_patch_target_source target source patch)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "Sunshine-NOAH patch: no target '${target}'")
    endif()
    cmake_path(NORMAL_PATH source)
    get_filename_component(source_name "${source}" NAME)
    get_filename_component(patch_name "${patch}" NAME_WE)
    set(root "${CMAKE_BINARY_DIR}/noah-patched")
    set(stage "${root}/stage-${patch_name}")
    set(out_dir "${root}/${patch_name}")
    set(patched "${out_dir}/${source_name}")

    set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}" "${patch}")

    file(REMOVE_RECURSE "${stage}")
    file(MAKE_DIRECTORY "${stage}" "${out_dir}")
    # Normalize both to LF so a CRLF checkout (core.autocrlf) cannot break the patch
    file(READ "${source}" text)
    string(REPLACE "\r\n" "\n" text "${text}")
    file(WRITE "${stage}/${source_name}" "${text}")
    file(READ "${patch}" text)
    string(REPLACE "\r\n" "\n" text "${text}")
    file(WRITE "${stage}/${patch_name}.patch" "${text}")

    # Outside any repository, git apply behaves like patch(1) relative to the working
    # directory. The ceiling stops git from finding a repository above the stage.
    set(git_apply "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${root}" "${GIT_EXECUTABLE}" apply --whitespace=nowarn)
    execute_process(COMMAND ${git_apply} --check "${patch}"
            WORKING_DIRECTORY "${stage}" RESULT_VARIABLE rc ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "Sunshine-NOAH patch ${patch} does not apply to ${source} "
                "(was the submodule updated?):\n${err}")
    endif()
    execute_process(COMMAND ${git_apply} "${patch_name}.patch"
            WORKING_DIRECTORY "${stage}" RESULT_VARIABLE rc ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "Sunshine-NOAH patch ${patch} failed on ${source}:\n${err}")
    endif()
    file(COPY_FILE "${stage}/${source_name}" "${patched}" ONLY_IF_DIFFERENT)
    file(REMOVE_RECURSE "${stage}")

    # Swap the original for the copy, with every other source made absolute so the
    # property means the same from this directory.
    get_target_property(sources "${target}" SOURCES)
    get_target_property(target_dir "${target}" SOURCE_DIR)
    set(new_sources "")
    set(found 0)
    foreach(entry IN LISTS sources)
        if(entry MATCHES "^\\$<")
            list(APPEND new_sources "${entry}")
            continue()
        endif()
        cmake_path(ABSOLUTE_PATH entry BASE_DIRECTORY "${target_dir}" NORMALIZE OUTPUT_VARIABLE absolute)
        if(absolute STREQUAL source)
            list(APPEND new_sources "${patched}")
            math(EXPR found "${found} + 1")
        else()
            list(APPEND new_sources "${absolute}")
        endif()
    endforeach()
    if(NOT found EQUAL 1)
        message(FATAL_ERROR "Sunshine-NOAH patch: ${source} is listed ${found} times in ${target}'s SOURCES, expected once")
    endif()
    set_property(TARGET "${target}" PROPERTY SOURCES "${new_sources}")
    message(STATUS "Sunshine-NOAH: ${target} builds ${source_name} with ${patch_name}.patch")
endfunction()
