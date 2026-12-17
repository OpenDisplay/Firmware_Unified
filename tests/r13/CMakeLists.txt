cmake_minimum_required(VERSION 3.16)
project(r13_interop C CXX)
# COMPAT reads pinned history from the checkout but resolves archive paths
# relative to each extracted peer. Reapply this on implicit reconfiguration.
foreach(var IN LISTS R13_GIT_VARS)
    unset(ENV{${var}})
endforeach()
set(ENV{GIT_DIR} "${R13_GIT_DIR}")
set(ENV{GIT_WORK_TREE} "${FIRMWARE}")
set(OD_REQUIRE_COMPAT ON)
# Reuse the SEC2 fixture and its exact build profile in both firmware revisions.
add_subdirectory("${FIRMWARE}/tests/host" host EXCLUDE_FROM_ALL)
get_target_property(sources od_sec2_test SOURCES)
list(REMOVE_ITEM sources sec2_test.c)
list(FILTER sources EXCLUDE REGEX "/od_ble_claim_runtime[.]c$")
set_property(TARGET od_sec2_test PROPERTY SOURCES ${sources} "${CMAKE_CURRENT_SOURCE_DIR}/peer.c")
target_include_directories(od_sec2_test PRIVATE "${FIRMWARE}/tests/host")
