cmake_minimum_required(VERSION 3.16)
project(r13_interop C CXX)
# Reuse the SEC2 fixture and its exact build profile in both firmware revisions.
add_subdirectory("${FIRMWARE}/tests/host" host EXCLUDE_FROM_ALL)
get_target_property(sources od_sec2_test SOURCES)
list(REMOVE_ITEM sources sec2_test.c)
list(FILTER sources EXCLUDE REGEX "/od_ble_claim_runtime[.]c$")
set_property(TARGET od_sec2_test PROPERTY SOURCES ${sources} "${CMAKE_CURRENT_SOURCE_DIR}/peer.c")
target_include_directories(od_sec2_test PRIVATE "${FIRMWARE}/tests/host")
