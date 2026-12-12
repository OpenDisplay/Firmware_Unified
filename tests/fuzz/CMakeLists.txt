# libFuzzer targets for the pre-authentication surface MIGRATION.md Gate 1 names: SEC2 frames,
# PIPE and the stored config.
#
# Added from tests/host/CMakeLists.txt and only under Clang, because -fsanitize=fuzzer is a Clang
# feature; gcc has no libFuzzer. The gcc job therefore skips these entirely, and the Clang job
# BUILDS them on every push even when it does not run them -- which is what keeps them from
# rotting into code nobody compiles.
#
# The SEC2 target links od_session_fake_dispatch and sec2_test.c's harness, the SAME ones the
# unit suite uses, so a finding reproduces in sec2_test.c, where it has to land to stay fixed.
#
# Run one directly:
#   build/fuzz/od_fuzz_sec2_frames -max_total_time=60 tests/fuzz/corpus/sec2_frames
# A crash writes its input to ./crash-<sha1>; add it to the corpus AND pin it as a numbered case
# in sec2_test.c, so the regression fails the ordinary gcc+clang run rather than only a fuzz
# run nobody triggers.

set(OD_FUZZ_FLAGS -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)

# The SEC2 sources are compiled INTO the target, not taken from the archive, so libFuzzer's
# coverage instrumentation reaches the code under test and not only the harness.
set(OD_FUZZ_SEC2 ${CMAKE_CURRENT_LIST_DIR}/../../shared/core)
add_executable(od_fuzz_sec2_frames fuzz_sec2_frames.c ../host/od_log_test_stub.c
    ${OD_FUZZ_SEC2}/od_sec2.c
    ${OD_FUZZ_SEC2}/od_sec2_rec.c
    ${OD_FUZZ_SEC2}/od_sec2_p256.c
    ${OD_FUZZ_SEC2}/od_gate.c
    ${OD_FUZZ_SEC2}/od_reply.c
    ${OD_FUZZ_SEC2}/od_dispatch.c)
target_link_libraries(od_fuzz_sec2_frames od_session_fake_dispatch)
target_include_directories(od_fuzz_sec2_frames PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(od_fuzz_sec2_frames PRIVATE ${OD_FUZZ_FLAGS})
target_link_options(od_fuzz_sec2_frames PRIVATE ${OD_FUZZ_FLAGS})
# A very short run under ctest proves the target starts, authenticates and survives its seeds.
# It is a smoke test, NOT the fuzzing -- that is tools/check.sh's fuzz step and manual soaks.
# New units go to a build-tree directory (libFuzzer writes into the FIRST corpus dir).
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/sec2_frames_new)
add_test(NAME fuzz_sec2_frames
         COMMAND od_fuzz_sec2_frames -runs=2000 -print_final_stats=0
                 ${CMAKE_CURRENT_BINARY_DIR}/sec2_frames_new
                 ${CMAKE_CURRENT_LIST_DIR}/corpus/sec2_frames)
set_tests_properties(fuzz_sec2_frames PROPERTIES
                     ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

foreach(target pipe_start pipe_data)
    add_executable(od_fuzz_${target}
        fuzz_${target}.c
        fuzz_pipe_support.c)
    target_link_libraries(od_fuzz_${target} od_shared)
    target_include_directories(od_fuzz_${target} PRIVATE ${CMAKE_CURRENT_LIST_DIR})
    target_compile_options(od_fuzz_${target} PRIVATE ${OD_FUZZ_FLAGS})
    target_link_options(od_fuzz_${target} PRIVATE ${OD_FUZZ_FLAGS})
    add_test(NAME fuzz_${target}
             COMMAND od_fuzz_${target} -runs=2000 -print_final_stats=0
                     ${CMAKE_CURRENT_LIST_DIR}/corpus/${target})
    set_tests_properties(fuzz_${target} PROPERTIES
                         ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
endforeach()

# The stored config through everything that reads it on demand: od_cfg_index (differential
# against od_config_tlv_walk), od_epd_cfg + od_epd, and od_action.
# drive_fixture.h supplies the fake medium and the recording panel bus.
set(OD_FUZZ_CORE ${CMAKE_CURRENT_LIST_DIR}/../../shared/core)
set(OD_FUZZ_DRIVE_SOURCES
    ${OD_FUZZ_CORE}/od_cfg_index.c
    ${OD_FUZZ_CORE}/od_epd.c
    ${OD_FUZZ_CORE}/od_epd_lut.c
    ${OD_FUZZ_CORE}/od_epd_cfg.c
    ${OD_FUZZ_CORE}/od_action.c
    ../host/od_log_test_stub.c)
foreach(candidates 0 1)
    set(target config_drive)
    if(candidates)
        set(target config_drive_candidates)
    endif()
    add_executable(od_fuzz_${target} fuzz_config_drive.c ${OD_FUZZ_DRIVE_SOURCES})
    target_compile_definitions(od_fuzz_${target} PRIVATE
        OD_CAP_PANEL_CANDIDATES=${candidates} OD_EPD_WITH_CANDIDATE_ESC=${candidates} OD_EPD_WITH_PIN_CHECK=${candidates})
    target_link_libraries(od_fuzz_${target} od_shared)
    target_include_directories(od_fuzz_${target} PRIVATE ${CMAKE_CURRENT_LIST_DIR}
                               ${CMAKE_CURRENT_LIST_DIR}/../host)
    target_compile_options(od_fuzz_${target} PRIVATE ${OD_FUZZ_FLAGS})
    target_link_options(od_fuzz_${target} PRIVATE ${OD_FUZZ_FLAGS})
    # libFuzzer writes to the first corpus directory, so each variant uses its own scratch corpus.
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${target}_new)
    add_test(NAME fuzz_${target}
             COMMAND od_fuzz_${target} -runs=2000 -print_final_stats=0
                     ${CMAKE_CURRENT_BINARY_DIR}/${target}_new
                     ${CMAKE_CURRENT_LIST_DIR}/corpus/config_drive)
    set_tests_properties(fuzz_${target} PROPERTIES
                         ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
endforeach()

add_executable(od_fuzz_seed_config_drive seed_config_drive.c
    ${OD_FUZZ_CORE}/od_cfg_index.c ../host/od_log_test_stub.c)
target_link_libraries(od_fuzz_seed_config_drive od_shared)
target_include_directories(od_fuzz_seed_config_drive PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../host)

# The SEC2 config policy (od_cfg_policy.c) and the OS2R marker decoder over arbitrary blobs, with
# od_sec2 stubbed so the selector byte picks the device state. Same seeds as the vectors.
add_executable(od_fuzz_cfg_policy fuzz_cfg_policy.c ../host/od_log_test_stub.c
    ../host/nvs_empty_test_stub.c
    ${OD_FUZZ_CORE}/od_cfg_policy.c
    ${OD_FUZZ_CORE}/od_factory_reset.c)
target_link_libraries(od_fuzz_cfg_policy od_shared)
target_include_directories(od_fuzz_cfg_policy PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(od_fuzz_cfg_policy PRIVATE ${OD_FUZZ_FLAGS})
target_link_options(od_fuzz_cfg_policy PRIVATE ${OD_FUZZ_FLAGS})
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/cfg_policy_new)
add_test(NAME fuzz_cfg_policy
         COMMAND od_fuzz_cfg_policy -runs=2000 -print_final_stats=0
                 ${CMAKE_CURRENT_BINARY_DIR}/cfg_policy_new
                 ${CMAKE_CURRENT_LIST_DIR}/corpus/cfg_policy)
set_tests_properties(fuzz_cfg_policy PROPERTIES
                     ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
