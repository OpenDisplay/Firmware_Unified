# shared/build_id.cmake against throwaway repositories: clean, dirty, untracked-only, a modified
# submodule hidden by git config, a tree inside another checkout, and explicit stamps.
#   cmake -DSCRIPT=<shared/build_id.cmake> -DWORK=<scratch dir> -P build_id_script_test.cmake

find_package(Git REQUIRED)
# The fixture and the script under test see no user or system git config (commit.gpgSign,
# init.defaultBranch, diff.ignoreSubmodules ...): only what the cases set themselves.
set(ENV{GIT_CONFIG_GLOBAL} /dev/null)
set(ENV{GIT_CONFIG_NOSYSTEM} 1)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(git dir)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -c user.name=t -c user.email=t@example.invalid
            -c commit.gpgSign=false -c protocol.file.allow=always -c init.defaultBranch=main -C "${dir}" ${ARGN}
    RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "git ${ARGN} in ${dir} failed")
  endif()
endfunction()

function(head dir out)
  execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse HEAD
                  OUTPUT_VARIABLE sha OUTPUT_STRIP_TRAILING_WHITESPACE)
  set(${out} "${sha}" PARENT_SCOPE)
endfunction()

# expect(<name> <root> <stamp> <want> [<git>]): each case starts from no output file, and the
# script must exit 0. <git> defaults to the git found above; "" is the no-git case.
function(expect name root stamp want)
  set(git "${GIT_EXECUTABLE}")
  if(ARGC GREATER 4)
    set(git "${ARGV4}")
  endif()
  set(out "${WORK}/out.c")
  file(REMOVE "${out}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DOUT=${out}" "-DSTAMP=${stamp}" "-DGIT=${git}"
            "-DROOT=${root}" -P "${SCRIPT}"
    RESULT_VARIABLE rc)
  set(text "<no output file>")
  if(EXISTS "${out}")
    file(READ "${out}" text)
  endif()
  if(NOT rc EQUAL 0 OR NOT text MATCHES "return \"${want}\";")
    message(SEND_ERROR "${name}: exit ${rc}, want \"${want}\", got: ${text}")
  else()
    message(STATUS "ok ${name}")
  endif()
endfunction()

set(r "${WORK}/repo")
file(MAKE_DIRECTORY "${r}")
git("${r}" init -q)
file(WRITE "${r}/a.txt" "a\n")
git("${r}" add a.txt)
git("${r}" commit -q -m one)
head("${r}" sha)

expect(clean "${r}" "" "${sha}")
file(WRITE "${r}/untracked.txt" "u\n")
expect(untracked_only "${r}" "" "${sha}")
file(WRITE "${r}/a.txt" "b\n")
expect(tracked_edit "${r}" "" "${sha}\\+")
git("${r}" checkout -q a.txt)
expect(reverted "${r}" "" "${sha}")

# A subdirectory of a checkout is not a checkout of its own: no ID.
file(MAKE_DIRECTORY "${r}/unpacked")
expect(inside_other_checkout "${r}/unpacked" "" "")

# A modified submodule counts even when git config says to ignore it.
set(s "${WORK}/sub")
file(MAKE_DIRECTORY "${s}")
git("${s}" init -q)
file(WRITE "${s}/s.txt" "s\n")
git("${s}" add s.txt)
git("${s}" commit -q -m sub)
git("${r}" submodule add -q "${s}" sub)
git("${r}" commit -q -m add-sub)
head("${r}" sha)
expect(with_submodule_clean "${r}" "" "${sha}")
git("${r}" config diff.ignoreSubmodules all)
git("${r}" config submodule.sub.ignore all)
file(WRITE "${r}/sub/s.txt" "changed\n")
expect(submodule_edit_hidden_by_config "${r}" "" "${sha}\\+")
git("${r}/sub" checkout -q s.txt)
file(WRITE "${r}/sub/untracked.txt" "u\n")
expect(submodule_untracked_only "${r}" "" "${sha}")

# Explicit stamps: plain hex as given, anything else no ID; never a marker.
file(WRITE "${r}/a.txt" "dirty\n")
expect(stamp_hex "${r}" "ABCdef0123" "ABCdef0123")
expect(stamp_slash "${r}" "ab/cd" "")
expect(stamp_dev "${r}" "bg22-dev" "")
expect(stamp_plus "${r}" "abcdef0+" "")

# No git: no ID.
expect(no_git "${r}" "" "" "")

# Unchanged text is not rewritten (an unchanged tree recompiles nothing). out.c is the no_git
# case's output.
set(out "${WORK}/out.c")
file(TIMESTAMP "${out}" t0 "%s.%f" UTC)
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
execute_process(COMMAND "${CMAKE_COMMAND}" "-DOUT=${out}" "-DSTAMP=" "-DGIT=" "-DROOT=${r}"
                -P "${SCRIPT}" RESULT_VARIABLE rc)
file(TIMESTAMP "${out}" t1 "%s.%f" UTC)
if(NOT rc EQUAL 0 OR t0 STREQUAL "" OR NOT t0 STREQUAL t1)
  message(SEND_ERROR "unchanged text was rewritten")
endif()

file(REMOVE_RECURSE "${WORK}")
