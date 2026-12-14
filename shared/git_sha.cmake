# The commit a firmware image is built from. The firmware-version reply (0x0043) carries it and
# the boot log prints it, so a host can prove which image a device runs.
#
# od_git_sha(<var>) sets <var> to the stamp, or to "" when the tree is not a git checkout or git
# is missing (the image then reports no SHA). An explicit stamp wins: the GIT_SHA cache variable,
# then SHA in the environment.
#
# The commit is read at configure time. Git's HEAD and its reflog are configure dependencies, so a
# commit, checkout or reset re-runs configure on the next incremental build rather than leaving
# the previous commit stamped. Uncommitted edits do not change the stamp.

set(_OD_GIT_SHA_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")

function(od_git_sha out_var)
  set(${out_var} "" PARENT_SCOPE)
  if(DEFINED GIT_SHA AND NOT "${GIT_SHA}" STREQUAL "")
    set(${out_var} "${GIT_SHA}" PARENT_SCOPE)
    return()
  endif()
  if(DEFINED ENV{SHA} AND NOT "$ENV{SHA}" STREQUAL "")
    set(${out_var} "$ENV{SHA}" PARENT_SCOPE)
    return()
  endif()

  find_package(Git QUIET)
  if(NOT GIT_FOUND)
    return()
  endif()
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${_OD_GIT_SHA_ROOT}" rev-parse HEAD
    OUTPUT_VARIABLE sha
    RESULT_VARIABLE rc
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(NOT rc EQUAL 0 OR NOT sha MATCHES "^[0-9a-f]+$")
    return()
  endif()

  foreach(git_file HEAD logs/HEAD)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${_OD_GIT_SHA_ROOT}" rev-parse --git-path ${git_file}
      OUTPUT_VARIABLE path
      RESULT_VARIABLE rc
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
    if(rc EQUAL 0)
      get_filename_component(path "${path}" ABSOLUTE BASE_DIR "${_OD_GIT_SHA_ROOT}")
      if(EXISTS "${path}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
      endif()
    endif()
  endforeach()
  set(${out_var} "${sha}" PARENT_SCOPE)
endfunction()

# od_build_id_source(<target>) adds to <target> a generated C file defining od_boot_app_build_id()
# (shared/core/od_boot_app.h), the build ID the boot screen shows. Unlike the stamp above it is
# read on every build by shared/build_id.cmake, so its dirty marker cannot go stale; the file is
# rewritten only when the commit or the dirty state changes, so an unchanged tree recompiles
# nothing. An explicit stamp (GIT_SHA, then $SHA) is used as given and carries no marker.
set(_OD_BUILD_ID_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/build_id.cmake")

function(od_build_id_source target)
  set(out "${CMAKE_CURRENT_BINARY_DIR}/od_build_id.c")
  set(stamp "")
  if(DEFINED GIT_SHA AND NOT "${GIT_SHA}" STREQUAL "")
    set(stamp "${GIT_SHA}")
  elseif(DEFINED ENV{SHA} AND NOT "$ENV{SHA}" STREQUAL "")
    set(stamp "$ENV{SHA}")
  endif()
  find_package(Git QUIET)
  set(git "")
  if(GIT_FOUND)
    set(git "${GIT_EXECUTABLE}")
  endif()
  add_custom_target(${target}_od_build_id
    COMMAND "${CMAKE_COMMAND}" "-DOUT=${out}" "-DSTAMP=${stamp}" "-DGIT=${git}"
            "-DROOT=${_OD_GIT_SHA_ROOT}" -P "${_OD_BUILD_ID_SCRIPT}"
    BYPRODUCTS "${out}"
    VERBATIM)
  target_sources(${target} PRIVATE "${out}")
endfunction()
