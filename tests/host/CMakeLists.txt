# Host build of shared/ + the test harness.
#
# This is the real enforcement of the shared/ boundary. .github/workflows/shared-boundary.yml
# is a grep: it sees #include lines and literal tokens, and structurally cannot see an
# extern-declared vendor symbol, a macro leaked through a target config header, or a libc
# call that does not exist on a freestanding target. Compiling shared/ for the host with a
# strict, warning-clean C99 toolchain does. See docs/DESIGN_REVIEW_2026-07-25.md § F4/F8.
#
#   cmake -S tests/host -B build && cmake --build build && ctest --test-dir build
#
# Green against an empty shared/ by design (docs/TEST_OWNERSHIP.md § "First step").

cmake_minimum_required(VERSION 3.16)
# CXX is here for ONE reason: two Nordic target sources are .cpp, and the suites that cover them
# compile the production file rather than a transcription of it. shared/ remains plain C and is
# still built by the C compiler -- the boundary checks in tools/check.sh enforce that separately.
project(od_host_tests C CXX)

enable_testing()
find_package(Threads REQUIRED)
# The SEC2 fake's P-256 (session_fake.c): nothing else on the host is a reference curve.
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

# -----------------------------------------------------------------------------------
# The contract: C99, no compiler extensions, warnings are errors.
# -----------------------------------------------------------------------------------
# No GNU extensions: shared/ must build under three unrelated vendor toolchains, and a
# GNU-ism that gcc accepts here is a failure discovered later on a target instead.
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Werror)
# clang 21+ flags a test fake's counter that is written but never asserted. Recording a call
# nothing checks is harmless in a fake, and the warning would otherwise need one exemption per
# fixture.
include(CheckCCompilerFlag)
check_c_compiler_flag(-Wunused-but-set-global OD_HAS_WUNUSED_BUT_SET_GLOBAL)
if(OD_HAS_WUNUSED_BUT_SET_GLOBAL)
    add_compile_options(-Wno-unused-but-set-global)
endif()

# Both gcc and clang are supported and CI runs both; neither is required locally. Select
# with -DCMAKE_C_COMPILER=clang. Anything else builds too, it is just not what CI gates on.
message(STATUS "od: C compiler is ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")

# -----------------------------------------------------------------------------------
# shared/ — one source list, shared with the three target builds.
# -----------------------------------------------------------------------------------
include(${CMAKE_CURRENT_LIST_DIR}/../../shared/sources.cmake)

if(OD_SHARED_SOURCES)
    add_library(od_shared STATIC ${OD_SHARED_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c)
    target_include_directories(od_shared PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    # BG22 changes the ABI of cap-sensitive shared structs and the PIPE reservation table. Compile
    # a real second variant; executable-local definitions cannot retroactively change od_shared.
    add_library(od_shared_silabs STATIC ${OD_SHARED_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c
        ../../shared/core/od_cfg_index.c)
    target_include_directories(od_shared_silabs PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    # The profile comes from shared/profiles.cmake, the same list the firmware compiles with;
    # OD_BOOT_LOGO_SIZES is host-only, because BG22 declines APP_BOOT and never builds the logo.
    target_compile_definitions(od_shared_silabs PUBLIC
        ${OD_PROFILE_SILABS}
        OD_BOOT_LOGO_SIZES=2)

    # The classic ESP32 profile negotiates a 16-frame PIPE window. Compile the complete shared
    # archive under that geometry so the derived reorder storage and queue assertions are tested,
    # rather than changing only the test translation unit after the archive was built.
    add_library(od_shared_pipe_w16 STATIC ${OD_SHARED_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c)
    target_include_directories(od_shared_pipe_w16 PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_shared_pipe_w16 PUBLIC
        OD_PIPE_MAX_W=16u
        OD_PIPE_MAX_N=16u)

    # Per-frame transfer progress is DEBUG-only; completion remains visible at INFO. Compile the
    # three state-owning translation units at that level so xfer_test exercises the code that
    # ships in debug target profiles. Executable-local definitions cannot alter objects already
    # compiled into od_shared.
    add_library(od_xfer_log_debug STATIC
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer.c
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_direct.c
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_partial.c)
    target_include_directories(od_xfer_log_debug PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_xfer_log_debug PUBLIC OD_CAP_PANEL_CANDIDATES=1
                                                 PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)

    # PIPE owns its negotiation record and INFO summary counters. Compile that translation unit
    # at DEBUG separately; od_xfer_state_t is log-level invariant, so it safely consumes the
    # ordinary INFO transfer archive while exercising the deployed DEBUG branch.
    add_library(od_pipe_log_debug STATIC
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_pipe.c)
    target_include_directories(od_pipe_log_debug PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_pipe_log_debug PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)

    # The parsed config dump is DEBUG-only. Compile both state-owning translation units at that
    # level so the debug fixture tests the code that target debug profiles actually include.
    add_library(od_config_log_debug STATIC
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_config.c
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_config_log.c)
    target_include_directories(od_config_log_debug PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_config_log_debug PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)

    # Deferral records are DEBUG-only and carry episode-suppression state in od_dispatch.c. Compile
    # that translation unit at the deployed debug level so the ordering fixture exercises both.
    add_library(od_dispatch_log_debug STATIC
        ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_dispatch.c)
    target_include_directories(od_dispatch_log_debug PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_dispatch_log_debug PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)

    # Dispatch-only fixtures define the four promoted od_xfer command entry points so they can
    # observe routing and scripted verdicts. Keep production od_xfer objects out of these archives;
    # otherwise any unrelated state query pulls them in and collides with the fixture definitions.
    # od_core is excluded too because reset composition owns transfer lifecycle, not dispatch tests.
    set(OD_SHARED_DISPATCH_FIXTURE_SOURCES
        ${OD_SHARED_SOURCES_PURE}
        ${OD_SHARED_SOURCES_HAL_CRYPTO}
        ${OD_SHARED_SOURCES_HAL_RADIO}
        ${OD_SHARED_SOURCES_HAL_NVS}
        ${OD_SHARED_SOURCES_APP_SESSION})
    # HAL_NVS for od_config_store_crc32 (the OS2K/OS2S records use it), over an empty medium.
    list(APPEND OD_SHARED_DISPATCH_FIXTURE_SOURCES ${CMAKE_CURRENT_LIST_DIR}/nvs_empty_test_stub.c)
    # Weak, inert claim-mode / reset / display-busy seams (claim_app_weak.c); a test overrides.
    list(APPEND OD_SHARED_DISPATCH_FIXTURE_SOURCES ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c)
    list(FILTER OD_SHARED_DISPATCH_FIXTURE_SOURCES EXCLUDE REGEX "/core/od_core\\.c$")
    add_library(od_shared_dispatch_fixture STATIC ${OD_SHARED_DISPATCH_FIXTURE_SOURCES})
    target_include_directories(od_shared_dispatch_fixture PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    add_library(od_shared_dispatch_fixture_silabs STATIC ${OD_SHARED_DISPATCH_FIXTURE_SOURCES}
        ../../shared/core/od_cfg_index.c)
    target_include_directories(od_shared_dispatch_fixture_silabs PUBLIC ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_shared_dispatch_fixture_silabs PUBLIC
        ${OD_PROFILE_SILABS}
        OD_BOOT_LOGO_SIZES=2)
    message(STATUS "od: shared/ has ${CMAKE_CURRENT_LIST_DIR} sources — building od_shared")
else()
    # No target code is imported yet. An INTERFACE library keeps every consumer below
    # writing `target_link_libraries(... od_shared)` unchanged, so the first real source
    # to land flips the branch above and nothing else in this file moves.
    add_library(od_shared INTERFACE)
    target_include_directories(od_shared INTERFACE ${OD_SHARED_INCLUDE_DIRS})
    message(STATUS "od: shared/ source list is empty (expected — scaffold; see shared/sources.cmake)")
endif()

# -----------------------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------------------
# canary: compiles the synced protocol headers under the flags above and checks a few
# wire invariants at compile time. Its job is to make this build non-vacuous while
# shared/ is empty — delete it once there are real sources. See canary.c.
add_executable(od_canary canary.c)
target_link_libraries(od_canary od_shared)
add_test(NAME canary COMMAND od_canary)

# span: od_span_t itself. Header-only, so nothing else in this file would compile it on its own
# terms -- and it is now the single place the config walk's "does this packet fit" arithmetic is
# written, after fifteen copies of it on the pre-auth surface were collapsed into one. A defect
# in od_span_split() is a defect in every caller simultaneously, which is precisely the shape of
# bug that a suite testing only the callers can miss.
add_executable(od_span_test span_test.c)
target_link_libraries(od_span_test od_shared)
add_test(NAME span COMMAND od_span_test)

# shuffle: od_shuffle.h, the bitmask shuffle over image indices. Header-only like od_span, so it
# is compiled here or nowhere. Checked across hundreds of random streams, because "every image
# once per round" can hold for one seed and fail for the next.
add_executable(od_shuffle_test shuffle_test.c)
target_link_libraries(od_shuffle_test od_shared)
add_test(NAME shuffle COMMAND od_shuffle_test)

set(slideshow_history_8 OD_SLIDESHOW_HISTORY=8)
set(slideshow_history_2 OD_SLIDESHOW_HISTORY=2)
set(slideshow_slots_8 OD_SLIDESHOW_HISTORY=8 OD_STORE_SLOT_MAX=8u)
set(slideshow_groups OD_CAP_GROUP_SELECTION=1 OD_SLIDESHOW_STORAGE=)
foreach(profile IN ITEMS history_8 history_2 slots_8 groups)
    set(slideshow_test od_slideshow_${profile}_test)
    add_executable(${slideshow_test} slideshow_test.c ../../shared/core/od_slideshow.c)
    target_include_directories(${slideshow_test} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${slideshow_test} PRIVATE
        OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 ${slideshow_${profile}})
    add_test(NAME slideshow_${profile} COMMAND ${slideshow_test})
endforeach()

foreach(profile IN ITEMS ordered ordered_groups)
    set(slideshow_test od_slideshow_${profile}_test)
    add_executable(${slideshow_test} slideshow_ordered_test.c od_log_test_stub.c
        ../../shared/core/od_action.c
        ../../shared/core/od_cmd_flash.c
        ../../shared/core/od_slideshow.c
        ../../shared/core/od_store_display.c
        ../../shared/core/od_store_registry.c)
    target_include_directories(${slideshow_test} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${slideshow_test} PRIVATE
        OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1
        OD_CAP_STORE_INVENTORY=1 OD_CAP_STORE_DISPLAY=1 OD_STORE_SLIDESHOW=1 OD_STORE_ORDERED_NAV=1
        OD_SLIDESHOW_HISTORY=8 OD_SLIDESHOW_STORAGE=)
    if(profile STREQUAL "ordered_groups")
        target_compile_definitions(${slideshow_test} PRIVATE
            OD_CAP_GROUP_SELECTION=1 OD_STORE_REPORT_BACKEND=1)
    endif()
    target_compile_options(${slideshow_test} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${slideshow_test} PRIVATE -Wl,--gc-sections)
    add_test(NAME slideshow_${profile} COMMAND ${slideshow_test})
endforeach()

# health: od_health's verdicts (docs/BG22_RAM_BUDGET.md section 4). The shipped default (escape
# pattern off) links od_shared; the opt-in pattern is compiled into a second executable directly.
add_executable(od_health_test health_test.c)
target_link_libraries(od_health_test od_shared)
add_test(NAME health COMMAND od_health_test)
add_executable(od_health_pattern_test health_test.c ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_health.c)
target_include_directories(od_health_pattern_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_health_pattern_test PRIVATE OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS=2u)
add_test(NAME health_pattern COMMAND od_health_pattern_test)
# health_rollback: the same od_health on a rollback target (Nordic MCUboot, ESP32 OTA rollback):
# confirm on a served write, revert on dead links, 24 h fallback, the deep-sleep hold.
add_executable(od_health_rollback_test health_rollback_test.c)
target_link_libraries(od_health_rollback_test od_shared)
add_test(NAME health_rollback COMMAND od_health_rollback_test)

add_executable(od_boot_payload_test boot_payload_test.c)
target_link_libraries(od_boot_payload_test od_shared)
add_test(NAME boot_payload COMMAND od_boot_payload_test)

add_executable(od_color_test color_test.c)
target_link_libraries(od_color_test od_shared)
add_test(NAME color COMMAND od_color_test)

# The source directly, not od_shared: od_net_a_sync() binds od_hal_adv2, and the three pure
# functions under test need no HAL at all. Keeping the policy half linkable without a fake
# stack is the point -- the record layout is a network specification, checkable on its own.
add_executable(od_net_a_test net_a_test.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_net_a.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_net_g.c)
target_link_libraries(od_net_a_test od_shared)
add_test(NAME net_a COMMAND od_net_a_test)

# silabs_adv2: the same policy over the production BG22 advertising sets.
add_executable(od_silabs_adv2_test silabs_adv2_test.c od_log_test_stub.c
    ../../shared/core/od_net_a.c
    ../../shared/core/od_net_g.c)
target_include_directories(od_silabs_adv2_test PRIVATE ${OD_SHARED_INCLUDE_DIRS} fake_silabs)
add_test(NAME silabs_adv2 COMMAND od_silabs_adv2_test)

# od_action over a fake od_cfg_index and fake effects, so od_shared (which carries the real
# index) is not linked.
# (v3/bg22's action_test.c; renamed on merge with v3/host-tests, whose action_test.c drives
# od_action over the real index and registers as `action` in drive_coverage.cmake.)
add_executable(od_action_fake_index_test action_fake_index_test.c od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_action.c)
target_include_directories(od_action_fake_index_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME action_fake_index COMMAND od_action_fake_index_test)

add_executable(od_boot_screen_test boot_screen_test.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_link_libraries(od_boot_screen_test od_shared)
add_test(NAME boot_screen COMMAND od_boot_screen_test)
# The same suite against a renderer without the scale-3 logo, as nRF52840 builds it. This object's
# definitions are linked first, so od_shared's od_boot_screen.o is never pulled in.
add_executable(od_boot_screen_logo2_test boot_screen_test.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_boot_screen.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_compile_definitions(od_boot_screen_logo2_test PRIVATE OD_BOOT_LOGO_SIZES=2 BOOT_TEST_EXPECT_LOGO_SIZES=2)
target_link_libraries(od_boot_screen_logo2_test od_shared)
add_test(NAME boot_screen_logo2 COMMAND od_boot_screen_logo2_test)

# shared/build_id.cmake, the boot screen's build ID, against throwaway git repositories.
add_test(NAME build_id_script COMMAND ${CMAKE_COMMAND}
    -DSCRIPT=${CMAKE_CURRENT_LIST_DIR}/../../shared/build_id.cmake
    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/build_id_script_test
    -P ${CMAKE_CURRENT_LIST_DIR}/build_id_script_test.cmake)

# zlib_inflate: the portable streaming inflater. C14.2 characterized its former heap and static
# storage modes with the same suite; the results were identical, so C14.4 retired heap selection
# and this permanent test now covers the one static implementation.
add_executable(od_zlib_inflate_test zlib_inflate_test.c)
target_link_libraries(od_zlib_inflate_test od_shared)
add_test(NAME zlib_inflate COMMAND od_zlib_inflate_test)

# The shared header rule both inflate engines apply. Its own suite because the ESP32 adapter
# cannot be linked here, so the rule is what carries the cross-engine claim.
add_executable(od_zlib_header_test zlib_header_test.c)
target_link_libraries(od_zlib_header_test od_shared)
add_test(NAME zlib_header COMMAND od_zlib_header_test)

# The vendored QR encoder. boot_screen_test compiles it too, but only through a rendered page --
# this pins the module bitmap itself so a re-vendor is a failing test, not a QR that scans
# differently on a shipped device.
add_executable(od_qrcode_test qrcode_test.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_include_directories(od_qrcode_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode)
add_test(NAME qrcode COMMAND od_qrcode_test)

add_executable(od_spake2_test spake2_test.c ${OD_CLAIM_SOFT_CURVE_SOURCES} ${OD_BEARSSL_HASH_SOURCES})
target_include_directories(od_spake2_test PRIVATE
    ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
add_test(NAME spake2 COMMAND od_spake2_test)

add_library(od_spake2_soft_ref OBJECT ${OD_CLAIM_SOFT_CURVE_SOURCES})
target_compile_definitions(od_spake2_soft_ref PRIVATE
    od_hal_crypto_spake2_share=soft_share od_hal_crypto_spake2_secret=soft_secret)
target_include_directories(od_spake2_soft_ref PRIVATE
    ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
foreach(suite silabs_spake2 silabs_spake2_vectors)
    add_executable(od_${suite}_test silabs_spake2_test.c
        ../../targets/efr32bg22-slc/od_p256_cryptoacc.c ${OD_BEARSSL_HASH_SOURCES})
    target_include_directories(od_${suite}_test PRIVATE fake_cryptoacc
        ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
    target_link_libraries(od_${suite}_test PRIVATE od_spake2_soft_ref OpenSSL::Crypto)
    target_link_options(od_${suite}_test PRIVATE -Wl,--wrap=br_wipe)
    add_test(NAME ${suite} COMMAND od_${suite}_test)
endforeach()
target_sources(od_silabs_spake2_vectors_test PRIVATE spake2_test.c)
target_compile_definitions(od_silabs_spake2_vectors_test PRIVATE OD_RFC_VECTORS)

add_executable(od_claim_random_test claim_random_test.c ${OD_CLAIM_RANDOM_SOURCE})
target_include_directories(od_claim_random_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME claim_random COMMAND od_claim_random_test)

set(spake2_wrap -Wl,--wrap=od_hal_crypto_spake2_share -Wl,--wrap=od_hal_crypto_spake2_secret)
add_executable(od_claim_crypto_test claim_crypto_test.c ${OD_CLAIM_CRYPTO_SOURCES}
    ../../shared/core/od_sec2_p256.c)
target_include_directories(od_claim_crypto_test PRIVATE
    ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
target_link_options(od_claim_crypto_test PRIVATE ${spake2_wrap}
    -Wl,--wrap=br_hkdf_produce -Wl,--wrap=br_sha224_update -Wl,--wrap=br_wipe)
add_test(NAME claim_crypto COMMAND od_claim_crypto_test)

# The BG22 printf family, checked against the host C library. The unit is compiled with its
# entry points renamed so the host libc stays the reference it is compared with.
add_library(od_printf_bg22 OBJECT ${CMAKE_CURRENT_LIST_DIR}/../../targets/efr32bg22-slc/od_printf.c)
target_compile_options(od_printf_bg22 PRIVATE -fno-builtin -U_FORTIFY_SOURCE)
target_compile_definitions(od_printf_bg22 PRIVATE
    printf=od_t_printf snprintf=od_t_snprintf vsnprintf=od_t_vsnprintf vprintf=od_t_vprintf
    puts=od_t_puts putchar=od_t_putchar)
add_executable(od_printf_bg22_test printf_bg22_test.c $<TARGET_OBJECTS:od_printf_bg22>)
target_compile_options(od_printf_bg22_test PRIVATE -Wno-format -Wno-format-extra-args)
add_test(NAME printf_bg22 COMMAND od_printf_bg22_test)

add_executable(od_zlib_pump_test zlib_pump_test.c)
target_link_libraries(od_zlib_pump_test od_shared)
add_test(NAME zlib_pump COMMAND od_zlib_pump_test)

add_executable(od_xfer_test xfer_test.c)
target_compile_definitions(od_xfer_test PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)
target_link_libraries(od_xfer_test od_xfer_log_debug od_shared)
add_test(NAME xfer COMMAND od_xfer_test)

# The completion summary is INFO even though frame heads and progress are DEBUG. Build the same
# behavioral suite against the ordinary shared archive to pin that shipping-profile distinction.
add_executable(od_xfer_info_test xfer_test.c)
target_link_libraries(od_xfer_info_test od_shared)
add_test(NAME xfer_info COMMAND od_xfer_info_test)

add_executable(od_xfer_silabs_test xfer_silabs_test.c imgstore_app_test_stub.c)
target_link_libraries(od_xfer_silabs_test od_shared_silabs)
add_test(NAME xfer_silabs COMMAND od_xfer_silabs_test)

add_library(od_xfer_auto STATIC
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_direct.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_partial.c)
target_include_directories(od_xfer_auto PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_xfer_auto PRIVATE OD_XFER_DIRECT_AUTO_END=1)
add_executable(od_xfer_auto_test xfer_auto_test.c od_log_test_stub.c)
target_link_libraries(od_xfer_auto_test od_xfer_auto od_shared)
add_test(NAME xfer_auto COMMAND od_xfer_auto_test)

add_executable(od_xfer_reply_session_test xfer_reply_session_test.c od_log_test_stub.c
    sec2_client_direct.c nvs_empty_test_stub.c)
target_link_libraries(od_xfer_reply_session_test od_session_fake)
add_test(NAME xfer_reply_session COMMAND od_xfer_reply_session_test)

add_executable(od_pipe_test pipe_test.c ../../shared/core/od_xfer.c)
target_compile_definitions(od_pipe_test PRIVATE OD_CAP_PANEL_CANDIDATES=1)
target_link_libraries(od_pipe_test od_shared)
add_test(NAME pipe COMMAND od_pipe_test)

add_executable(od_pipe_debug_test pipe_test.c)
target_compile_definitions(od_pipe_debug_test PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)
target_link_libraries(od_pipe_debug_test od_pipe_log_debug od_shared)
add_test(NAME pipe_debug COMMAND od_pipe_debug_test)

add_executable(od_pipe_w16_test pipe_test.c)
target_link_libraries(od_pipe_w16_test od_shared_pipe_w16)
add_test(NAME pipe_w16 COMMAND od_pipe_w16_test)

add_executable(od_pipe_off_test
    imgstore_app_test_stub.c
    pipe_off_test.c od_xfer_app_test_stub.c)
target_link_libraries(od_pipe_off_test od_shared_silabs)
add_test(NAME pipe_off COMMAND od_pipe_off_test)

# adv_control: the loop-owned advertising policy machine (correctness review F4) driven against
# a scripted fake HAL. The fake supplies od_hal_adv_{program,start,stop} at LINK time, exactly
# as a target does — shared/ binds its HAL at link time, so there is no injection seam to fake
# around and the test exercises the real linkage.
#
# What this cannot prove, stated so a green run is not over-quoted: AD-record bytes, that
# NimBLE accepts the call sequence, and that a target's callback-to-loop bridge publishes
# coherently. Those need the Milestone 0 byte fixture and a board.
add_executable(od_adv_control_test adv_control_test.c)
target_link_libraries(od_adv_control_test od_shared)
add_test(NAME adv_control COMMAND od_adv_control_test)

# config_asm: chunked CONFIG_WRITE reassembly (correctness review F3). Pure state machine over
# a byte stream, so the host test IS the coverage -- there is no target-specific behaviour to
# leave unverified here, unlike the advertising controller.
#
# Every rejection case asserts the result is not COMPLETE, which is the same assertion as
# "storage did not change": COMPLETE is the only result that lets a caller write NVS.
add_executable(od_config_asm_test config_asm_test.c)
target_link_libraries(od_config_asm_test od_shared)
add_test(NAME config_asm COMMAND od_config_asm_test)

add_executable(od_config_asm_cap_test config_asm_cap_test.c)
target_link_libraries(od_config_asm_cap_test od_shared_silabs)
add_test(NAME config_asm_cap COMMAND od_config_asm_cap_test)

# config_store: the stored record's framing, CRC and bounds over a fake MEDIUM -- one that holds
# bytes and injects failures, and knows nothing about magic, versions or checksums. The record
# shape is asserted as literal little-endian bytes rather than by re-encoding it, so a change
# made in both the writer and the reader still fails here.
#
# Built against both caps, because OD_CONFIG_MAX_SIZE is the one thing that differs per target
# and it decides what is refused -- and because it changes the ABI of the structs this module
# static-asserts against (CLAUDE.md decision 12).
add_executable(od_config_store_test config_store_test.c)
target_link_libraries(od_config_store_test od_shared)
add_test(NAME config_store COMMAND od_config_store_test)

add_executable(od_config_store_cap_test config_store_test.c)
target_link_libraries(od_config_store_cap_test od_shared_silabs)
add_test(NAME config_store_cap COMMAND od_config_store_cap_test)

add_executable(od_odf_test odf_test.c od_log_test_stub.c
    ${OD_SHARED_SOURCES_APP_ODF}
    ../../shared/core/od_cfg_index.c)
target_link_libraries(od_odf_test od_shared)
add_test(NAME odf COMMAND od_odf_test)

# i2c_contract: shared/hal/od_hal_i2c.h as an EXECUTABLE contract. The assertions are about
# framing and bus selection -- where STOPs fall, and which pins an operation reaches -- because
# those are what an engine gets wrong while still returning plausible bytes. Bound here to a
# reference engine; the per-target adapters bind to the same body.
add_executable(od_i2c_contract_ref_test
    i2c_contract_ref_test.c
    od_log_test_stub.c
    fake_i2c/i2c_wire.c
    fake_i2c/i2c_ref_impl.c)
target_include_directories(od_i2c_contract_ref_test PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_i2c_contract_ref_test od_shared)
add_test(NAME i2c_contract_ref COMMAND od_i2c_contract_ref_test)

# silabs_i2c_trace: the BG22 TNB132M transport at the EDGES. NOT covered by the BG22 NFC tests,
# which fake od_nfc_app_read/write -- above the transport -- and so say nothing about START
# placement, ACK sampling or the NACK on a final read byte. Binds the production hal/od_hal_i2c.c
# to fake GPIO and delay. It must never assert stuck-bus behaviour: that engine reads SDA only.
add_executable(od_silabs_i2c_trace_test
    silabs_i2c_trace_test.c
    fake_silabs/em_gpio.c
    ../../targets/efr32bg22-slc/hal/od_hal_i2c.c)
target_include_directories(od_silabs_i2c_trace_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
    ../../targets/efr32bg22-slc)
target_link_libraries(od_silabs_i2c_trace_test od_shared_silabs)
add_test(NAME silabs_i2c_trace COMMAND od_silabs_i2c_trace_test)

# silabs_nfc: the BG22 function that writes an NFC record, over a model of the chip's memory. Compile
# it without pulling the Bluetooth stack into the host build.
set(silabs_ble ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/efr32bg22-slc/opendisplay_ble.c)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${silabs_ble})
file(READ ${silabs_ble} silabs_ble_source)
string(REGEX MATCH "\nstatic uint8_t s_od_nfc_write_blocks[^\n]*\n" silabs_nfc "${silabs_ble_source}")
foreach(function IN ITEMS od_nfc_type3_paged_block_read16 od_nfc_type3_paged_block_write16
                          od_nfc_tnb132m_prime_type3 od_nfc_write_record_raw)
    string(REGEX MATCH "\nstatic [a-z]+ ${function}[(][^{;]*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
        silabs_body "${silabs_ble_source}")
    if(NOT silabs_nfc OR NOT silabs_body)
        message(FATAL_ERROR "silabs_nfc could not extract ${function}() from ${silabs_ble}")
    endif()
    string(APPEND silabs_nfc "${silabs_body}\n")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/silabs_nfc.inc CONTENT "${silabs_nfc}")
add_executable(od_silabs_nfc_test silabs_nfc_test.c fake_silabs/em_gpio.c)
target_include_directories(od_silabs_nfc_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} fake_silabs ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME silabs_nfc COMMAND od_silabs_nfc_test)

# nordic_i2c_trace: the PREREQUISITE the plan gained after step 4's review. An adapter that hands
# pins to an engine can transpose SCL and SDA, and that compiles, links and passes everything else
# here -- it is exactly what shipped in b5bdffe. The trace is labelled by pin CONFIG BYTE, the two
# the DataBus record carries, so a swap moves every clock edge onto the data line and fails.
# Binds the production od_hal_i2c.c and opendisplay_i2c.c.
add_executable(od_nordic_i2c_trace_test
    nordic_i2c_trace_test.c
    od_log_test_stub.c
    fake_nordic_i2c/od_gpio_trace.c
    ../../targets/nordic-zephyr/src/od_hal_i2c.c
    ../../targets/nordic-zephyr/src/opendisplay_i2c.c)
target_include_directories(od_nordic_i2c_trace_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_nordic_i2c
    ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr
    ../../targets/nordic-zephyr/src)
target_link_libraries(od_nordic_i2c_trace_test od_shared)
add_test(NAME nordic_i2c_trace COMMAND od_nordic_i2c_trace_test)

# nordic_npm1300: the production driver of the nPM1300 over a model of the chip.
add_executable(od_nordic_npm1300_test nordic_npm1300_test.c
    ../../targets/nordic-zephyr/src/od_smp_lock.c)
target_include_directories(od_nordic_npm1300_test PRIVATE fake_zephyr ../../targets/nordic-zephyr/src)
target_link_libraries(od_nordic_npm1300_test od_shared)
add_test(NAME nordic_npm1300 COMMAND od_nordic_npm1300_test)

# sensor_sht40: the shared driver's DEVICE POLICY over the fake wire -- reset and fallback
# addresses, the write/delay/read ordering (two transactions, not a repeated START), both CRC-8
# words independently, conversion and clamping, the poll TTL, the invalid-sample marker, and the
# two-pass retry the Nordic port had dropped.
add_executable(od_sensor_sht40_test
    sensor_sht40_test.c
    od_log_test_stub.c
    fake_i2c/i2c_wire.c
    fake_i2c/i2c_ref_impl.c)
target_include_directories(od_sensor_sht40_test PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_sensor_sht40_test od_shared)
add_test(NAME sensor_sht40 COMMAND od_sensor_sht40_test)

# sensor_bq27220: first-match-only walk, two-byte voltage / one-byte SOC widths, the repeated
# START each register read needs, the charging TRI-STATE (unknown is not "not charging"), cache
# invalidation on a failed read, the SOC clamp and the TTL across a 32-bit wrap.
add_executable(od_sensor_bq27220_test
    sensor_bq27220_test.c
    od_log_test_stub.c
    fake_i2c/i2c_wire.c
    fake_i2c/i2c_ref_impl.c)
target_include_directories(od_sensor_bq27220_test PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_sensor_bq27220_test od_shared)
add_test(NAME sensor_bq27220 COMMAND od_sensor_bq27220_test)

# batt_low: per-chemistry thresholds, strikes, recovery, charging, the primary-cell latch and the
# gauge percentage.
add_executable(od_batt_low_test batt_low_test.c)
target_link_libraries(od_batt_low_test od_shared)
add_test(NAME batt_low COMMAND od_batt_low_test)

# touch_gt911: the shared driver against a register-addressed fake part. The MSD expectations were
# written from the donor's format comment BEFORE the packing code, because that comment is the only
# normative description of the layout that exists and three independent hosts implement it.
#
# The map cases are the ones worth reading, and the obvious probe does NOT work: a driver that
# caches raw and maps at pack time re-maps the cached value to the same pixel, so the latched
# release agrees byte for byte. What separates them is change detection -- two raw coordinates that
# CLIP to the same pixel are one sample with the map before the cache and two after it.
# No od_log_test_stub.c: this suite defines _od_log itself so it can COUNT records -- an
# unsupported touch_ic_type must be diagnosed once, not once per service pass.
add_executable(od_touch_gt911_test
    touch_gt911_test.c)
target_include_directories(od_touch_gt911_test PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_touch_gt911_test od_shared)
add_test(NAME touch_gt911 COMMAND od_touch_gt911_test)

# silabs_storage: the BG22 overlay, where od_config_asm's reassembly state and the NVM3 record are
# one object. The two static asserts in the storage file compare LAYOUT; this compares SEQUENCING
# -- the header is written over the four live assembler state words, so the order of capture,
# write and reset is the whole correctness argument and no offsetof can check it. Production
# opendisplay_config_storage.c over a fake NVM3; no Python needed, unlike the corpus profiles.
add_executable(od_silabs_storage_test
    silabs_storage_test.c
    fake_silabs/nvm3_fake.c
    ../../targets/efr32bg22-slc/od_hal_nvs.c
    ../../targets/efr32bg22-slc/od_nvm3_purge.c
    ../../targets/efr32bg22-slc/od_raw_recovery_key.c
    ../../targets/efr32bg22-slc/opendisplay_config_storage.c)
# The TARGET's own config/ is on the path, not a stub copy of it: the storage guard compares
# OD_CONFIG_MAX_SIZE against NVM3_DEFAULT_MAX_OBJECT_SIZE, and a hand-mirrored copy of the
# second one silently stops testing the real relationship the moment either moves.
target_include_directories(od_silabs_storage_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
    ../../targets/efr32bg22-slc
    ../../targets/efr32bg22-slc/config)
target_link_libraries(od_silabs_storage_test od_shared_silabs)
add_test(NAME silabs_storage COMMAND od_silabs_storage_test)

# silabs_purge: the BG22 storage purge over a ring-model NVM3 in which repackNeeded() never
# clears (the real soft threshold on this layout). Proves the purge ends, turns the ring once and
# never calls nvm3_repack().
add_executable(od_silabs_purge_test
    silabs_purge_test.c
    ../../targets/efr32bg22-slc/od_nvm3_purge.c)
target_include_directories(od_silabs_purge_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
    ../../shared/core
    ../../targets/efr32bg22-slc)
target_compile_definitions(od_silabs_purge_test PRIVATE OD_BG22_DIAG=2)
add_test(NAME silabs_purge COMMAND od_silabs_purge_test)

# silabs_slot_draw: the production BG22 display file's draw from a stored image slot (0x004B)
# over fake BGAPI, a recording panel shim and an image store. Proves a two-plane frame (BWR, BWY,
# GRAY4) reaches the panel as two planes, split where a 0x0070 upload splits it, and that a
# single-plane frame streams unchanged.
add_executable(od_silabs_slot_draw_test
    silabs_slot_draw_test.c
    silabs_slot_draw_stubs.c
    ../../targets/efr32bg22-slc/app.c
    ../../targets/efr32bg22-slc/app_bm.c
    ../../shared/core/od_slideshow.c
    ../../targets/efr32bg22-slc/od_cmd_silabs.c
    ${OD_SHARED_SOURCES_APP_FLASH_RAW}
    ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
    ../../targets/efr32bg22-slc/od_cmd_flash.c
    nvs_empty_test_stub.c
    od_nfc_app_test_stub.c
    session_fake.c
    aes128.c
    fake_silabs/em_gpio.c
    fake_silabs/fake_silabs_bgapi.c
    ../../targets/efr32bg22-slc/od_link_policy.c
    ../../targets/efr32bg22-slc/od_inflate_app.c
    ../../third_party/qrcode/qrcode.c
    ../../targets/efr32bg22-slc/opendisplay_pipe.c
    ../../targets/efr32bg22-slc/opendisplay_display.cpp)
target_include_directories(od_silabs_slot_draw_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
    ../../targets/efr32bg22-slc
    ../../third_party)
target_compile_definitions(od_silabs_slot_draw_test PRIVATE
    OD_BG22_DIAG=0 OD_IDENT_TARGET=OD_IDENT_TARGET_SILABS)
target_compile_options(od_silabs_slot_draw_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_silabs_slot_draw_test PRIVATE -Wl,--gc-sections)
target_link_libraries(od_silabs_slot_draw_test od_shared_silabs OpenSSL::Crypto)
add_test(NAME silabs_slot_draw COMMAND od_silabs_slot_draw_test)

# BG22 live drive commands, transfer and panel adapter, with a recording rail and bus.
add_executable(od_silabs_drive_mode_test
    silabs_drive_mode_test.c od_log_test_stub.c ${OD_CLAIM_EPD_SOURCE}
    session_fake.c aes128.c
    ../../shared/core/od_cfg_index.c ../../shared/core/od_drive_rect.c
    ../../shared/core/od_epd.c ../../shared/core/od_epd_lut.c
    ../../targets/efr32bg22-slc/od_cmd_drive.c
    ../../targets/efr32bg22-slc/od_display_drive.cpp
    ../../targets/efr32bg22-slc/opendisplay_display.cpp
    ../../targets/efr32bg22-slc/od_inflate_app.c
    ../../targets/efr32bg22-slc/od_link_policy.c
    ../../targets/efr32bg22-slc/od_epd_adapter.cpp
    ../../targets/efr32bg22-slc/od_epd_shim.cpp
    ../../third_party/qrcode/qrcode.c)
target_include_directories(od_silabs_drive_mode_test PRIVATE
    fake_silabs ../../targets/efr32bg22-slc ../../third_party)
target_compile_definitions(od_silabs_drive_mode_test PRIVATE OD_BG22_DIAG=0 OD_EPD_WITH_PIN_CHECK=1
    OD_EPD_WITH_ASYNC=1 OD_CAP_BLE_CLAIM=1)
target_compile_options(od_silabs_drive_mode_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_silabs_drive_mode_test PRIVATE -Wl,--gc-sections)
target_link_libraries(od_silabs_drive_mode_test od_shared_silabs OpenSSL::Crypto)
add_test(NAME silabs_drive_mode COMMAND od_silabs_drive_mode_test)
add_test(NAME silabs_drive_mode_active_low COMMAND od_silabs_drive_mode_test active_low)

# Exercise the grouped START branch alongside the shipped BG22 handler.
add_library(od_silabs_grouped_start OBJECT ../../targets/efr32bg22-slc/od_cmd_drive.c)
target_include_directories(od_silabs_grouped_start PRIVATE fake_silabs ../../targets/efr32bg22-slc)
target_compile_definitions(od_silabs_grouped_start PRIVATE OD_IMGSTORE_GROUPS=1
    od_cmd_app_drive_write_start=grouped_drive_write_start)
target_link_libraries(od_silabs_grouped_start PRIVATE od_shared_silabs)
target_sources(od_silabs_drive_mode_test PRIVATE $<TARGET_OBJECTS:od_silabs_grouped_start>)

# The Nordic build's own switch: without it the target refuses a split frame.
set(nordic_build ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/nordic-zephyr/zephyr/CMakeLists.txt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${nordic_build})
file(STRINGS ${nordic_build} nordic_split_halves REGEX "^ +OD_XFER_SPLIT_HALVES=1$")
string(STRIP "${nordic_split_halves}" nordic_split_halves)

# Slot-command replies with each NOR profile, using the production raw backend and target hooks.
foreach(target IN ITEMS silabs nordic nordic_no_report nordic_owner nordic_recovery nordic_adopt_ordered
                       nordic_erase nordic_actions nordic_groups)
    set(flash_test od_flash_cmd_${target}_test)
    add_executable(${flash_test}
        flash_cmd_test.c
        ${OD_SHARED_SOURCES_APP_FLASH_RAW}
        ${OD_SHARED_SOURCES_APP_XFER}
        ../../shared/core/od_cmd.c
        ../../shared/core/od_reply.c
        ../../shared/core/od_txq.c
        ../../shared/core/od_config_asm.c
        ../../shared/core/od_color.c
        ../../shared/core/od_config_store.c
        ../../shared/core/od_imgstore.c
        ../../shared/core/od_store_mark.c
        ../../shared/core/od_cfg_index.c
        ../../shared/core/od_config_tlv.c
        nvs_empty_test_stub.c)
    target_include_directories(${flash_test} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    if(target STREQUAL "silabs")
        target_sources(${flash_test} PRIVATE
            ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
            ../../shared/core/od_slideshow.c
            ../../targets/efr32bg22-slc/od_cmd_flash.c
            ../../targets/efr32bg22-slc/od_cmd_silabs.c
            ../../targets/efr32bg22-slc/opendisplay_pipe.c
            fake_silabs/fake_silabs_bgapi.c)
        target_include_directories(${flash_test} PRIVATE
            ../../targets/efr32bg22-slc fake_silabs)
        target_compile_definitions(${flash_test} PRIVATE ${OD_PROFILE_SILABS} OD_TEST_NORDIC=0
            OD_IDENT_TARGET=OD_IDENT_TARGET_SILABS)
    else()
        target_sources(${flash_test} PRIVATE
            ../../targets/nordic-zephyr/src/od_cmd_flash.c
            ${OD_SHARED_SOURCES_APP_STORE_REGISTRY}
            ../../targets/nordic-zephyr/src/od_cmd_config.c
            ../../targets/nordic-zephyr/src/opendisplay_display.c
            ../../targets/nordic-zephyr/src/od_rail.c
            ../../targets/nordic-zephyr/src/opendisplay_pipe.c
            ../../shared/core/od_core.c
            ../../targets/nordic-zephyr/src/od_inflate_app.c
            ${OD_SHARED_SOURCES_APP_RXQ}
            ${OD_SHARED_SOURCES_APP_INFLATE}
            ../../shared/core/od_zlib_inflate.c)
        target_include_directories(${flash_test} PRIVATE
            ../../targets/nordic-zephyr/src ../../targets/nordic-zephyr/panel fake_zephyr)
        target_compile_definitions(${flash_test} PRIVATE
            OD_CAP_IMGSTORE=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1 OD_TEST_NORDIC=1
            OD_CAP_SPI_RAW=1 OD_IDENT_TARGET=OD_IDENT_TARGET_NRF52840 OD_EPD_WITH_BUSY_LATCH=1
            ${nordic_split_halves})
        if(target STREQUAL "nordic")
            target_compile_definitions(${flash_test} PRIVATE CONFIG_OD_CARRIER_NOR=1)
        endif()
        if(target STREQUAL "nordic_owner")
            target_compile_definitions(${flash_test} PRIVATE OD_STORE_LEGACY_OWNER=1)
        else()
            target_compile_definitions(${flash_test} PRIVATE
                OD_CAP_STORE_INVENTORY=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1)
        endif()
        if(target STREQUAL "nordic" OR target STREQUAL "nordic_adopt_ordered" OR
           target STREQUAL "nordic_erase" OR target STREQUAL "nordic_actions")
            target_sources(${flash_test} PRIVATE
                ../../shared/core/od_slideshow.c
                ../../shared/core/od_slideshow_sources.c
                ../../targets/nordic-zephyr/src/opendisplay_sensor_npm1300.c)
            target_compile_definitions(${flash_test} PRIVATE
                OD_CAP_STORE_DISPLAY=1 OD_CAP_SLIDESHOW=1
                OD_STORE_SLIDESHOW=1 OD_STORE_SLIDESHOW_CAPACITY=3)
        endif()
        if(target STREQUAL "nordic_groups")
            target_compile_definitions(${flash_test} PRIVATE OD_IMGSTORE_GROUPS=1)
        endif()
        if(target STREQUAL "nordic_recovery" OR target STREQUAL "nordic_groups" OR
           target STREQUAL "nordic_adopt_ordered" OR target STREQUAL "nordic_erase")
            target_compile_definitions(${flash_test} PRIVATE
                OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_ERASE=1 OD_STORE_FACTORY_RESET=1)
        endif()
        if(target STREQUAL "nordic_recovery" OR target STREQUAL "nordic_groups")
            target_sources(${flash_test} PRIVATE ../../shared/core/od_cmd_spi_raw.c)
            target_compile_definitions(${flash_test} PRIVATE OD_CAP_STORE_INITIALIZE=1
                OD_CAP_STORE_WRITE=1)
        endif()
        if(target STREQUAL "nordic_adopt_ordered")
            target_compile_definitions(${flash_test} PRIVATE OD_STORE_ORDERED_NAV=1 OD_STORE_RUNTIME_SETTINGS=1)
        endif()
        # The qualified test build's wiring of the action runner into the display queue and the
        # config-write remount; the store adapter and the runner are faked.
        if(target STREQUAL "nordic_actions")
            target_sources(${flash_test} PRIVATE ${OD_BLE_CLAIM_SOURCE}
                ${OD_SHARED_SOURCES_APP_LED} ${OD_SHARED_SOURCES_APP_BUZZER}
                ../../targets/nordic-zephyr/src/opendisplay_led.c
                ../../targets/nordic-zephyr/src/opendisplay_buzzer.c)
            target_compile_definitions(${flash_test} PRIVATE CONFIG_OD_NORDIC_STORE_REGISTRY=1
                CONFIG_OD_NORDIC_STORE_QUALIFIED=1 OD_EPD_WITH_ASYNC=1)
        endif()
    endif()
    target_compile_options(${flash_test} PRIVATE -ffunction-sections -fdata-sections)
    # flash_cmd_nordic links the real opendisplay_display.c and needs --gc-sections to drop unused code.
    target_link_options(${flash_test} PRIVATE -Wl,--gc-sections)
    add_test(NAME flash_cmd_${target} COMMAND ${flash_test})
    if(target STREQUAL "nordic_recovery")
        # The process-wide binding counter cannot issue new tokens after this case.
        add_test(NAME flash_cmd_initialize_capacity COMMAND ${flash_test} --initialize-capacity)
    endif()
endforeach()

add_executable(od_nor_record_test nor_record_test.c ${OD_SHARED_SOURCES_APP_FLASH_RECORD})
target_include_directories(od_nor_record_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME nor_record COMMAND od_nor_record_test)
add_executable(od_imgstore_recovery_test imgstore_recovery_test.c
    ${OD_SHARED_SOURCES_APP_RAW_RECOVERY}
    ${OD_SHARED_SOURCES_APP_ODF}
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c)
target_link_libraries(od_imgstore_recovery_test od_shared)
add_test(NAME imgstore_recovery COMMAND od_imgstore_recovery_test)

add_executable(od_flash_nor_device_test flash_nor_device_test.c od_log_test_stub.c
    ${OD_SHARED_SOURCES_HAL_SPI_NOR})
target_include_directories(od_flash_nor_device_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME flash_nor_device COMMAND od_flash_nor_device_test)

# nordic_rail: the panel rail shared by the display and the EN04 carrier flash, and the flash's
# session control, over a pin-level fake of the rail and the part.
add_executable(od_nordic_rail_test nordic_rail_test.c od_log_test_stub.c
    ../../targets/nordic-zephyr/src/od_rail.c
    ../../targets/nordic-zephyr/src/od_carrier_nor.c
    ../../targets/nordic-zephyr/src/od_carrier_pins.c)
target_include_directories(od_nordic_rail_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_nordic_rail_test PRIVATE OD_CARRIER_PINS=1)
add_test(NAME nordic_rail COMMAND od_nordic_rail_test)
add_test(NAME nordic_rail_active_low COMMAND od_nordic_rail_test active_low)

# nordic_battery: the battery divider's enable pin around a measurement.
add_executable(od_nordic_battery_test nordic_battery_test.c od_log_test_stub.c
    ../../targets/nordic-zephyr/src/od_pin_codec.c
    ../../targets/nordic-zephyr/src/opendisplay_battery.c)
target_include_directories(od_nordic_battery_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME nordic_battery COMMAND od_nordic_battery_test)

# nordic_ab_record: the store evidence and slideshow preference objects on the nRF52840 od_records
# partition, over a NOR fake of the partition that cuts power inside any program or erase.
add_executable(od_nordic_ab_record_test nordic_ab_record_test.c od_log_test_stub.c nvs_empty_test_stub.c
    ../../targets/nordic-zephyr/src/od_ab_record.c
    ../../targets/nordic-zephyr/src/od_hal_nvs_records.c)
target_include_directories(od_nordic_ab_record_test PRIVATE fake_nordic_records
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_nordic_ab_record_test od_shared)
add_test(NAME nordic_ab_record COMMAND od_nordic_ab_record_test)

# nordic_store_registry: the module flash and the EN04 carrier flash as registry stores in the
# Nordic test build, over the real legacy store and carrier session, with both parts faked.
add_executable(od_nordic_store_registry_test nordic_store_registry_test.c od_log_test_stub.c
    nvs_empty_test_stub.c
    ../../targets/nordic-zephyr/src/od_rail.c
    ../../targets/nordic-zephyr/src/od_carrier_nor.c
    ../../targets/nordic-zephyr/src/od_carrier_pins.c
    ../../targets/nordic-zephyr/src/od_store_nordic.c
    ../../shared/core/od_store_registry.c
    ../../shared/core/od_store_raw.c
    ../../shared/core/od_imgstore.c
    ../../shared/core/od_flash_nor.c)
target_include_directories(od_nordic_store_registry_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_nordic_store_registry_test od_shared)
target_compile_definitions(od_nordic_store_registry_test PRIVATE OD_CARRIER_PINS=1
    OD_CAP_IMGSTORE=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1 OD_STORE_REGISTRY=1
    OD_CAP_STORE_INVENTORY=1 OD_IMGSTORE_DECODE=1)
add_test(NAME nordic_store_registry COMMAND od_nordic_store_registry_test)

# nordic_store_qualified: the same two parts with the qualified test build's adoption by mark,
# uploads, erase, display and physical reset.
add_executable(od_nordic_store_qualified_test nordic_store_qualified_test.c od_log_test_stub.c
    nvs_empty_test_stub.c
    ../../targets/nordic-zephyr/src/od_rail.c
    ../../targets/nordic-zephyr/src/od_carrier_nor.c
    ../../targets/nordic-zephyr/src/od_carrier_pins.c
    ../../targets/nordic-zephyr/src/od_store_nordic.c
    ../../shared/core/od_store_adopt.c
    ../../shared/core/od_store_mark.c
    ../../shared/core/od_store_reset.c
    ../../shared/core/od_store_registry.c
    ../../shared/core/od_store_raw.c
    ../../shared/core/od_imgstore.c
    ../../shared/core/od_flash_nor.c)
target_include_directories(od_nordic_store_qualified_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_nordic_store_qualified_test od_shared)
target_compile_definitions(od_nordic_store_qualified_test PRIVATE OD_CARRIER_PINS=1
    OD_CAP_IMGSTORE=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1 OD_STORE_REGISTRY=1
    OD_CAP_STORE_INVENTORY=1 OD_IMGSTORE_DECODE=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_WRITE=1
    OD_CAP_STORE_ERASE=1 OD_CAP_STORE_DISPLAY=1
    OD_CAP_STORE_INITIALIZE=1 OD_RAW_STORE_CONTEXTS=1)
add_test(NAME nordic_store_qualified COMMAND od_nordic_store_qualified_test)

# nordic_initialize: owner-confirmed initialization of either part in the qualified test build,
# driven through the shared single INITIALIZE (od_store_adopt.c), with cuts.
add_executable(od_nordic_initialize_test nordic_initialize_test.c od_log_test_stub.c
    ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
    nvs_empty_test_stub.c
    ../../shared/core/od_cfg_index.c
    ../../targets/nordic-zephyr/src/opendisplay_config_parser.c
    ../../targets/nordic-zephyr/src/od_cmd_flash.c
    ../../targets/nordic-zephyr/src/od_rail.c
    ../../targets/nordic-zephyr/src/od_carrier_nor.c
    ../../targets/nordic-zephyr/src/od_carrier_pins.c
    ../../targets/nordic-zephyr/src/od_store_nordic.c
    ../../shared/core/od_store_adopt.c
    ../../shared/core/od_store_registry.c
    ../../shared/core/od_store_mark.c
    ../../shared/core/od_store_reset.c
    ../../shared/core/od_store_raw.c
    ../../shared/core/od_imgstore.c
    ../../shared/core/od_flash_nor.c)
target_include_directories(od_nordic_initialize_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_nordic_initialize_test od_shared)
target_compile_definitions(od_nordic_initialize_test PRIVATE OD_CARRIER_PINS=1
    CONFIG_OD_CARRIER_NOR=1 CONFIG_OD_NORDIC_STORE_REGISTRY=1
    OD_CAP_IMGSTORE=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1 OD_STORE_REGISTRY=1
    OD_CAP_STORE_INVENTORY=1 OD_IMGSTORE_DECODE=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_WRITE=1
    OD_CAP_STORE_ERASE=1 OD_CAP_STORE_DISPLAY=1
    OD_CAP_STORE_INITIALIZE=1 OD_RAW_STORE_CONTEXTS=1)
add_test(NAME nordic_initialize COMMAND od_nordic_initialize_test)

# nordic_slideshow: the qualified build's action runner and ordered slideshow across both stores,
# with the loop's calls from od_action_app_nordic.c, over the same faked parts and the real
# slideshow preference object.
# Compile the BT callback without pulling the Zephyr Bluetooth stack into the host build.
set(nordic_ble ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/nordic-zephyr/src/opendisplay_ble.c)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${nordic_ble})
file(READ ${nordic_ble} nordic_ble_source)
string(REGEX MATCH "static void disconnected[(][^\n]*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
    nordic_disconnect "${nordic_ble_source}")
if(NOT nordic_disconnect)
    message(FATAL_ERROR "nordic_slideshow could not extract disconnected() from ${nordic_ble}")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nordic_disconnect.inc CONTENT "${nordic_disconnect}\n")
add_executable(od_nordic_slideshow_test nordic_slideshow_test.c od_log_test_stub.c
    nvs_empty_test_stub.c
    ../../targets/nordic-zephyr/src/od_rail.c
    ../../targets/nordic-zephyr/src/od_carrier_nor.c
    ../../targets/nordic-zephyr/src/od_carrier_pins.c
    ../../targets/nordic-zephyr/src/od_store_nordic.c
    ../../targets/nordic-zephyr/src/od_ab_record.c
    ../../targets/nordic-zephyr/src/od_hal_nvs_records.c
    ../../targets/nordic-zephyr/src/od_action_app_nordic.c
    ../../shared/core/od_store_adopt.c
    ../../shared/core/od_action.c
    ../../shared/core/od_slideshow.c
    ../../shared/core/od_slideshow_sources.c
    ../../shared/core/od_store_display.c
    ../../shared/core/od_store_mark.c
    ../../shared/core/od_store_reset.c
    ../../shared/core/od_store_registry.c
    ../../shared/core/od_store_raw.c
    ../../shared/core/od_imgstore.c
    ../../shared/core/od_flash_nor.c)
target_include_directories(od_nordic_slideshow_test PRIVATE fake_zephyr fake_nordic_records
    ${CMAKE_CURRENT_BINARY_DIR} ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_nordic_slideshow_test od_shared)
target_compile_definitions(od_nordic_slideshow_test PRIVATE OD_CARRIER_PINS=1 CONFIG_OD_CARRIER_NOR=1
    OD_CAP_IMGSTORE=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1 OD_STORE_REGISTRY=1
    OD_CAP_STORE_INVENTORY=1 OD_IMGSTORE_DECODE=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_WRITE=1
    OD_CAP_STORE_ERASE=1 OD_CAP_STORE_DISPLAY=1
    OD_CAP_STORE_INITIALIZE=1 OD_RAW_STORE_CONTEXTS=1 OD_CAP_SPI_RAW=1 OD_CAP_SLIDESHOW=1 OD_STORE_SLIDESHOW=1
    OD_STORE_ORDERED_NAV=1 OD_STORE_SLIDESHOW_CAPACITY=2)
target_compile_options(od_nordic_slideshow_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_nordic_slideshow_test PRIVATE -Wl,--gc-sections)
add_test(NAME nordic_slideshow COMMAND od_nordic_slideshow_test)

# nordic_npm1300: where the event layer and the restart call the driver, and what outlives a restart.
set(nordic_wdt ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/nordic-zephyr/src/od_hal_wdt.c)
set(nordic_npm1300 ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/nordic-zephyr/src/opendisplay_sensor_npm1300.c)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${nordic_wdt} ${nordic_npm1300})
file(READ ${nordic_wdt} nordic_wdt_source)
file(READ ${nordic_npm1300} nordic_npm1300_source)
set(od_c_body "[(]void[)]\n[{]\n([\t#][^\n]*\n|\n)*[}]\n")
string(REGEX MATCH "\nstatic void update_msd_payload${od_c_body}" nordic_msd "${nordic_ble_source}")
string(REGEX MATCH "\nvoid opendisplay_ble_process${od_c_body}" nordic_loop "${nordic_ble_source}")
string(REGEX MATCH "\nvoid opendisplay_ble_reload_config_from_nvm${od_c_body}" nordic_reload
    "${nordic_ble_source}")
string(REGEX MATCH "\nvoid od_hal_reset_reboot${od_c_body}" nordic_reboot "${nordic_wdt_source}")
string(REGEX MATCH "\nstatic enum mgmt_cb_return smp_guard[(][^{]*[{]\n([\t#][^\n]*\n|\n)*[}]\n" nordic_smp
    "${nordic_ble_source}")
if(NOT nordic_msd OR NOT nordic_loop OR NOT nordic_reload OR NOT nordic_reboot OR NOT nordic_smp)
    message(FATAL_ERROR "nordic_npm1300 could not extract the callers of the driver")
endif()
function(od_nordic_npm1300_call name body calls)
    if(${body} MATCHES "${calls}")
        target_compile_definitions(od_nordic_npm1300_test PRIVATE ${name}=1)
    else()
        target_compile_definitions(od_nordic_npm1300_test PRIVATE ${name}=0)
    endif()
endfunction()
od_nordic_npm1300_call(NPM1300_POLL_IN_MSD nordic_msd "npm1300_poll[(]")
od_nordic_npm1300_call(NPM1300_POLL_BEFORE_CLAIM nordic_loop "npm1300_poll[(].*claim_reserved[(]")
od_nordic_npm1300_call(NPM1300_RELEASE_BEFORE_RELOAD nordic_reload
    "npm1300_release[(].*od_flash_reload_config[(]")
od_nordic_npm1300_call(NPM1300_RELEASE_BEFORE_BOOT_RELOAD nordic_ble_source
    "npm1300_release[(][)][^\n]*\n\t\tconfig_loaded = loadGlobalConfig[(]")
od_nordic_npm1300_call(NPM1300_RELEASE_BEFORE_REBOOT nordic_reboot
    "npm1300_release[(].*NVIC_SystemReset[(]")
od_nordic_npm1300_call(NPM1300_UPDATE_SEEN nordic_smp "od_smp_command_seen[(]k_uptime_get_32[(][)][)]")
od_nordic_npm1300_call(NPM1300_KEPT_OVER_RESTART nordic_npm1300_source
    "\nstatic __noinit uint32_t s_kept")

foreach(suite IN ITEMS store_registry store_qualified initialize slideshow)
    target_sources(od_nordic_${suite}_test PRIVATE
        ../../targets/nordic-zephyr/src/platform/nrf52840/od_board_nrf52840.c)
    target_compile_definitions(od_nordic_${suite}_test PRIVATE CONFIG_OD_PLATFORM_NRF52840=1)
endforeach()

# time_silabs: compile the production BG22 adapter over fake sleeptimer/udelay primitives. The
# load-bearing case crosses the underlying 32-bit tick rollover and proves conversion happens in
# 64 bits before the public millisecond result is narrowed.
add_executable(od_time_silabs_test
    time_silabs_test.c
    ../../targets/efr32bg22-slc/od_hal_time.c)
target_include_directories(od_time_silabs_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs)
target_link_libraries(od_time_silabs_test od_shared_silabs)
add_test(NAME time_silabs COMMAND od_time_silabs_test)

add_executable(od_silabs_app_sleep_test silabs_app_sleep_test.c
    ../../targets/efr32bg22-slc/app.c
    ../../targets/efr32bg22-slc/app_bm.c
    ../../shared/core/od_action.c
    ../../shared/core/od_cfg_index.c)
target_include_directories(od_silabs_app_sleep_test PRIVATE
    fake_silabs ../../targets/efr32bg22-slc)
target_link_libraries(od_silabs_app_sleep_test od_shared_silabs)
add_test(NAME silabs_app_sleep COMMAND od_silabs_app_sleep_test)

add_executable(od_silabs_secret_sleep_test silabs_app_sleep_test.c
    ../../targets/efr32bg22-slc/app.c
    ../../targets/efr32bg22-slc/app_bm.c
    ../../targets/efr32bg22-slc/od_hal_secret.c
    fake_silabs/nvm3_fake.c
    ../../shared/core/od_action.c
    ../../shared/core/od_cfg_index.c
    ../../shared/core/od_config_store.c
    ../../shared/core/od_config_tlv.c)
target_include_directories(od_silabs_secret_sleep_test PRIVATE
    fake_silabs ../../targets/efr32bg22-slc ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_silabs_secret_sleep_test PRIVATE
    ${OD_PROFILE_SILABS} OD_BOOT_LOGO_SIZES=2 OD_CAP_BLE_CLAIM=1 OD_EPD_WITH_ASYNC=1)
target_compile_options(od_silabs_secret_sleep_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_silabs_secret_sleep_test PRIVATE -Wl,--gc-sections)
add_test(NAME silabs_secret_sleep COMMAND od_silabs_secret_sleep_test)

# silabs_adv_restart: the BG22 advertising restarts and link events over a radio with one
# connection slot. Compile the functions without pulling the Bluetooth stack into the host build.
set(silabs_ble ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/efr32bg22-slc/opendisplay_ble.c)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${silabs_ble})
file(READ ${silabs_ble} silabs_ble_source)
string(REGEX MATCH "#define OD_ADV_INTERVAL_IDLE_SLOTS.*#define OD_ADV_BOOST_MS[^\n]*\n"
    silabs_adv_restart "${silabs_ble_source}")
foreach(function IN ITEMS od_advertising_api_ok od_advertising_restart_ok od_publish_button_msd
                          od_apply_advertising_timing od_adv_app_boost od_advertising_interval_tick
                          opendisplay_ble_restart_advertising opendisplay_ble_on_event
                          opendisplay_ble_set_connectable adv_wait_timer_expired
                          od_advertising_first_start od_advertising_wait_tick)
    string(REGEX MATCH "\n[a-z][a-z0-9_ ]* ${function}[(][^\n]*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
        silabs_body "${silabs_ble_source}")
    if(NOT silabs_body)
        message(FATAL_ERROR "silabs_adv_restart could not extract ${function}() from ${silabs_ble}")
    endif()
    string(APPEND silabs_adv_restart "${silabs_body}\n")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/silabs_adv_restart.inc
    CONTENT "${silabs_adv_restart}")
add_executable(od_silabs_adv_restart_test silabs_adv_restart_test.c)
target_include_directories(od_silabs_adv_restart_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} fake_silabs ../../targets/efr32bg22-slc)
target_compile_definitions(od_silabs_adv_restart_test PRIVATE OD_BG22_DIAG=0)
target_link_libraries(od_silabs_adv_restart_test od_shared_silabs)
add_test(NAME silabs_adv_restart COMMAND od_silabs_adv_restart_test)

# silabs_boot_screen: whether a BG22 start draws the start picture, runs a BOOT action and starts the
# tracker adverts, on a supply that a refresh pulls down. The decisions are part of the boot function,
# which needs the vendor stack. Take them alone.
string(REGEX MATCH
    "\n  if [(][^\n]*[)] [{]\n(    [^\n]*\n|  [}] else[^\n]*\n)*    opendisplay_display_boot_apply[(][)];\n  [}]\n"
    silabs_boot_screen "${silabs_ble_source}")
string(REGEX MATCH
    "\n  if [(][^\n]*[)] [{]\n    od_action_trigger[(]OD_TRIG_BOOT[^\n]*\n  [}]\n"
    silabs_boot_action "${silabs_ble_source}")
string(REGEX MATCH
    "\n  if [(][^\n]*[)] [{]\n    od_net_a_sync[(][^\n]*\n    od_net_g_sync[(][^\n]*\n  [}]\n"
    silabs_boot_trackers "${silabs_ble_source}")
string(REGEX MATCH "\n  if [(][^\n]*[)] [{]\n    opendisplay_ble_boot_screen_due[(]true[)];\n  [}]\n"
    silabs_boot_due "${silabs_ble_source}")
string(REGEX MATCH "\n  const bool may_draw = [^\n]*\n" silabs_boot_may_draw "${silabs_ble_source}")
string(REGEX MATCH "#define OD_BOOT_DRAWS_MAX.*#define OD_BOOT_DRAWS_MAGIC[^\n]*\n"
    silabs_boot_draws "${silabs_ble_source}")
foreach(function IN ITEMS opendisplay_ble_boot_screen_due od_boot_may_draw
        opendisplay_ble_boot_screen_try)
    string(REGEX MATCH "\n[a-z][a-z0-9_ ]* ${function}[(][^\n]*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
        silabs_body "${silabs_ble_source}")
    if(NOT silabs_body)
        message(FATAL_ERROR "silabs_boot_screen could not extract ${function}() from ${silabs_ble}")
    endif()
    string(APPEND silabs_boot_draws "${silabs_body}\n")
endforeach()
if(NOT silabs_boot_screen OR NOT silabs_boot_action OR NOT silabs_boot_trackers OR
   NOT silabs_boot_due OR NOT silabs_boot_may_draw)
    message(FATAL_ERROR "silabs_boot_screen could not extract the decisions from ${silabs_ble}")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/silabs_boot_screen.inc CONTENT
"${silabs_boot_draws}
static void boot(void)
{${silabs_boot_due}  settings_read();${silabs_boot_trackers}${silabs_boot_may_draw}${silabs_boot_action}${silabs_boot_screen}}
")
add_executable(od_silabs_boot_screen_test silabs_boot_screen_test.c)
target_include_directories(od_silabs_boot_screen_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} fake_silabs ../../targets/efr32bg22-slc ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_silabs_boot_screen_test PRIVATE ${OD_PROFILE_SILABS})
add_test(NAME silabs_boot_screen COMMAND od_silabs_boot_screen_test)

# logging: the same shared implementation under the two deployed truncation profiles, plus a
# capability-off build that deliberately supplies no log HAL. Compile the production source
# directly so each executable gets exactly one profile rather than the aggregate archive's default.
set(OD_LOG_SHARED_SOURCE ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_log.c)
add_executable(od_log_esp_test log_test.c ${OD_LOG_SHARED_SOURCE})
target_include_directories(od_log_esp_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_log_esp_test PRIVATE
    OD_LOG_TEXT_MAX=232u OD_LOG_RAW_TEXT_MAX=232u)
target_link_libraries(od_log_esp_test Threads::Threads)
add_test(NAME log_esp COMMAND od_log_esp_test)

add_executable(od_log_nordic_test log_test.c ${OD_LOG_SHARED_SOURCE})
target_include_directories(od_log_nordic_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_log_nordic_test PRIVATE
    OD_LOG_TEXT_MAX=253u OD_LOG_RAW_TEXT_MAX=255u)
target_link_libraries(od_log_nordic_test Threads::Threads)
add_test(NAME log_nordic COMMAND od_log_nordic_test)

add_executable(od_log_off_test log_off_test.c ${OD_LOG_SHARED_SOURCE})
target_include_directories(od_log_off_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_log_off_test PRIVATE OD_CAP_LOG=0)
target_compile_options(od_log_off_test PRIVATE -O0)
add_test(NAME log_off COMMAND od_log_off_test)

add_executable(od_nordic_log_hal_test
    nordic_log_hal_test.c
    ../../targets/nordic-zephyr/src/od_hal_log.c)
target_include_directories(od_nordic_log_hal_test PRIVATE
    ${OD_SHARED_INCLUDE_DIRS}
    ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr)
# The record bounds the Nordic firmware is built with, so the terminator rewrite is exercised at
# the sizes it actually sees (targets/nordic-zephyr/zephyr/CMakeLists.txt).
target_compile_definitions(od_nordic_log_hal_test PRIVATE
    OD_LOG_TEXT_MAX=253u OD_LOG_RAW_TEXT_MAX=255u)
add_test(NAME nordic_log_hal COMMAND od_nordic_log_hal_test)

# Nordic EPD GPIO fallback: compile the production direct-register writer over a fake nRF GPIO
# register surface. This pins the one-time decode contract and the mode-0 edge/data ordering;
# transfer-rate qualification still requires a board and oscilloscope.
add_executable(od_nordic_epd_bitbang_test
    nordic_epd_bitbang_test.c
    ../../targets/nordic-zephyr/src/od_epd_spi_bitbang.c)
target_include_directories(od_nordic_epd_bitbang_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_nrf_gpio
    ../../targets/nordic-zephyr/src)
add_test(NAME nordic_epd_bitbang COMMAND od_nordic_epd_bitbang_test)

# Compile each production board policy independently. The exact nRF54 signal tuples are a
# package-routing contract; a port-level approximation would incorrectly admit cross-pairs.
foreach(OD_EPD_POLICY IN ITEMS NRF52840 NRF54L15 NRF54LM20A)
    string(TOLOWER ${OD_EPD_POLICY} OD_EPD_POLICY_LOWER)
    if(OD_EPD_POLICY STREQUAL "NRF52840")
        set(OD_EPD_POLICY_SOURCE ../../targets/nordic-zephyr/src/platform/nrf52840/od_board_nrf52840.c)
        set(OD_EPD_POLICY_DEFINE CONFIG_OD_PLATFORM_NRF52840=1)
    elseif(OD_EPD_POLICY STREQUAL "NRF54L15")
        set(OD_EPD_POLICY_SOURCE ../../targets/nordic-zephyr/src/platform/nrf54/od_board_nrf54l15.c)
        set(OD_EPD_POLICY_DEFINE CONFIG_SOC_NRF54L15=1)
    else()
        set(OD_EPD_POLICY_SOURCE ../../targets/nordic-zephyr/src/platform/nrf54/od_board_nrf54lm20a.c)
        set(OD_EPD_POLICY_DEFINE CONFIG_SOC_NRF54LM20A=1)
    endif()
    add_executable(od_nordic_epd_policy_${OD_EPD_POLICY_LOWER}_test
        nordic_epd_policy_test.c ${OD_EPD_POLICY_SOURCE})
    target_include_directories(od_nordic_epd_policy_${OD_EPD_POLICY_LOWER}_test PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr
        ../../targets/nordic-zephyr/src ../../shared/protocol)
    target_compile_definitions(od_nordic_epd_policy_${OD_EPD_POLICY_LOWER}_test PRIVATE
        ${OD_EPD_POLICY_DEFINE} OD_TEST_POLICY_${OD_EPD_POLICY}=1)
    add_test(NAME nordic_epd_policy_${OD_EPD_POLICY_LOWER}
        COMMAND od_nordic_epd_policy_${OD_EPD_POLICY_LOWER}_test)
endforeach()

add_executable(od_nordic_flash_spi_test nordic_flash_spi_test.c
    ../../targets/nordic-zephyr/src/od_board_common.c
    ../../targets/nordic-zephyr/src/od_hal_spi.c)
target_include_directories(od_nordic_flash_spi_test PRIVATE
    fake_nordic_spim fake_zephyr ../../targets/nordic-zephyr/src ../../shared/hal)
target_compile_definitions(od_nordic_flash_spi_test PRIVATE
    OD_FLASH_SPI_HOST_TEST=1 CONFIG_OD_PLATFORM_NRF52840=1 CONFIG_OD_CARRIER_NOR=1)
add_test(NAME nordic_flash_spi COMMAND od_nordic_flash_spi_test)

# Production SPIM backend over deterministic nrfx/IRQ/semaphore fakes. Build all three compile-time
# instance selections, plus the strict qualification variant that has no bit-bang references.
function(add_nordic_epd_spim_test suffix platform_define)
    set(target od_nordic_epd_spim_${suffix}_test)
    add_executable(${target}
        nordic_epd_spim_test.c
        fake_nordic_spim/nrfx_fake.c
        ../../targets/nordic-zephyr/src/od_epd_spi_nrfx.c)
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_nordic_spim
        ../../targets/nordic-zephyr/src
        ../../targets/nordic-zephyr/panel
        ../../shared/core)
    target_compile_definitions(${target} PRIVATE
        OD_EPD_SPI_HOST_TEST=1 ${platform_define} ${ARGN})
    add_test(NAME nordic_epd_spim_${suffix} COMMAND ${target})
endfunction()

add_nordic_epd_spim_test(nrf52840 CONFIG_OD_PLATFORM_NRF52840=1)
add_nordic_epd_spim_test(nrf54l15 CONFIG_SOC_NRF54L15=1)
add_nordic_epd_spim_test(nrf54lm20a CONFIG_SOC_NRF54LM20A=1)
add_nordic_epd_spim_test(nrf52840_strict CONFIG_OD_PLATFORM_NRF52840=1
    OD_EPD_SPI_REQUIRE_SPIM=1)

# Stored slot and drive faults over the Nordic panel adapter, shared executor and fake SPIM bus.
# The carrier variant also checks every failed display asks the loop to end a carrier flash session.
function(add_nordic_panel_fault_test target test_name)
    add_executable(${target}
        nordic_panel_fault_test.c od_log_test_stub.c
        fake_nordic_spim/nrfx_fake.c
        ../../targets/nordic-zephyr/src/opendisplay_display.c
        ../../targets/nordic-zephyr/src/od_rail.c
        ../../targets/nordic-zephyr/src/od_carrier_pins.c
        ../../targets/nordic-zephyr/src/od_epd_nordic.c
        ../../targets/nordic-zephyr/src/od_epd_spi_nrfx.c
        ../../shared/core/od_display.c
        ../../shared/core/od_epd_cfg.c
        ${OD_SHARED_SOURCES_APP_EPD})
    target_include_directories(${target} PRIVATE
        fake_nordic_spim fake_zephyr
        ../../targets/nordic-zephyr/src ../../targets/nordic-zephyr/panel)
    target_compile_definitions(${target} PRIVATE
        OD_CAP_IMGSTORE=1 OD_CAP_DRIVE_WRITE=1 OD_EPD_SPI_HOST_TEST=1 CONFIG_OD_PLATFORM_NRF52840=1
        OD_IDENT_TARGET=OD_IDENT_TARGET_NRF52840 OD_EPD_WITH_BUSY_LATCH=1 ${nordic_split_halves})
    target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${target} PRIVATE -Wl,--gc-sections)
    target_link_libraries(${target} PRIVATE od_shared)
    add_test(NAME ${test_name} COMMAND ${target})
    target_compile_definitions(${target} PRIVATE ${ARGN})
endfunction()
add_nordic_panel_fault_test(od_nordic_panel_fault_test nordic_panel_fault)
add_nordic_panel_fault_test(od_nordic_panel_fault_carrier_test nordic_panel_fault_carrier
    CONFIG_OD_CARRIER_NOR=1)

# config_tlv: the config-blob walk and its CRC. The walk is the PRE-AUTH attack surface -- this
# blob is parsed at boot from storage a client can write -- so the cases that matter are the
# hostile ones, and the CRC is checked DIFFERENTIALLY against an independent transcription of
# the shipped algorithm rather than against constants derived from the code under test.
add_executable(od_config_tlv_test config_tlv_test.c)
target_link_libraries(od_config_tlv_test od_shared)
add_test(NAME config_tlv COMMAND od_config_tlv_test)

add_executable(od_deep_sleep_test deep_sleep_test.c)
target_link_libraries(od_deep_sleep_test od_shared)
add_test(NAME deep_sleep COMMAND od_deep_sleep_test)

add_executable(od_wake_info_test wake_info_test.c)
target_link_libraries(od_wake_info_test od_shared)
add_test(NAME wake_info COMMAND od_wake_info_test)

add_executable(od_sleep_hold_test sleep_hold_test.c)
target_link_libraries(od_sleep_hold_test od_shared)
add_test(NAME sleep_hold COMMAND od_sleep_hold_test)

# BG22 panel fault injection through the production USART driver, adapter, and C shim.
add_executable(od_silabs_epd_fault_test
    silabs_epd_fault_test.c
    ../../targets/efr32bg22-slc/od_epd_io_silabs.c
    ../../targets/efr32bg22-slc/od_epd_adapter.cpp
    ../../targets/efr32bg22-slc/od_epd_shim.cpp
    ../../shared/core/od_cfg_index.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c)
target_include_directories(od_silabs_epd_fault_test PRIVATE
    fake_silabs ../../targets/efr32bg22-slc)
target_compile_definitions(od_silabs_epd_fault_test PRIVATE OD_EPD_WITH_PIN_CHECK=1)
target_link_libraries(od_silabs_epd_fault_test od_shared_silabs)
add_test(NAME silabs_epd_fault COMMAND od_silabs_epd_fault_test)
set_tests_properties(silabs_epd_fault PROPERTIES TIMEOUT 10)

# epd_seq: the shared od_epd sequence executor over a recording io table -- the escapes no panel
# on the bench exercises (CS_SELECT, READ/WRITE_SCRATCH) and the refuse-before-any-I/O rule.
# od_epd.c is compiled in directly: it is the APP_EPD tier, which od_shared does not take.
add_executable(od_epd_seq_test epd_seq_test.c ../../shared/core/od_epd.c ../../shared/core/od_epd_lut.c
    ../../shared/core/od_ble_claim_epd.c)
target_compile_definitions(od_epd_seq_test PRIVATE OD_EPD_WITH_CANDIDATE_ESC=1
    OD_EPD_WITH_ASYNC=1 OD_EPD_WITH_BUSY_LATCH=1)
target_link_libraries(od_epd_seq_test od_shared)
add_test(NAME epd_seq COMMAND od_epd_seq_test)

foreach(candidates 0 1)
    add_executable(od_panel_candidates_${candidates}_test panel_candidates_test.c
        ../../shared/core/od_cfg_index.c
        ../../shared/core/od_epd_cfg.c
        ../../shared/core/od_epd.c
        ../../shared/core/od_epd_lut.c
        od_log_test_stub.c)
    target_compile_definitions(od_panel_candidates_${candidates}_test PRIVATE
        OD_CAP_PANEL_CANDIDATES=${candidates}
        OD_EPD_WITH_CANDIDATE_ESC=${candidates} OD_EPD_WITH_PIN_CHECK=${candidates})
    if(candidates)
        target_compile_definitions(od_panel_candidates_1_test PRIVATE
            OD_CAP_IMGSTORE=1 OD_CFG_INDEX_CONTROLLER=1 OD_CAP_READ_IDENT=1 OD_CAP_DRIVE_WRITE=1
            OD_IDENT_NATIVE_PANELS=1 OD_IDENT_TARGET=OD_IDENT_TARGET_ESP32)
        target_sources(od_panel_candidates_1_test PRIVATE
            ../../shared/core/od_cmd_drive.c ../../shared/core/od_cmd_ident.c
            ../../shared/core/od_display.c ../../shared/core/od_drive_rect.c)
    endif()
    target_link_libraries(od_panel_candidates_${candidates}_test od_shared)
    add_test(NAME panel_candidates_${candidates} COMMAND od_panel_candidates_${candidates}_test)
endforeach()
add_test(NAME panel_candidate_escape_draw COMMAND od_panel_candidates_1_test --escape-draw)

add_executable(od_drive_pin_check_test drive_cmd_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ../../shared/core/od_cmd_drive.c
    ../../shared/core/od_drive_rect.c
    ../../shared/core/od_cmd_spi_raw.c
    ../../shared/core/od_cfg_index.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c)
target_compile_definitions(od_drive_pin_check_test PRIVATE
    OD_EPD_WITH_PIN_CHECK=1 OD_EPD_WITH_CANDIDATE_ESC=1 OD_CAP_PANEL_CANDIDATES=0)
target_link_libraries(od_drive_pin_check_test od_shared_silabs)
add_test(NAME drive_pin_check COMMAND od_drive_pin_check_test)

# epd_lut: the 0xAF compressed-slot inflater, the per-family table lint and the waveform cache,
# against every table in panels/waves (lut_vectors.inc, from gen_lut_vectors.py).
add_executable(od_epd_lut_test epd_lut_test.c ../../shared/core/od_epd_lut.c)
target_include_directories(od_epd_lut_test PRIVATE ../../shared/core ${CMAKE_CURRENT_LIST_DIR})
add_test(NAME epd_lut COMMAND od_epd_lut_test)
add_test(NAME check_modes COMMAND bash ${CMAKE_CURRENT_LIST_DIR}/test_check_modes.sh
         ${CMAKE_CURRENT_BINARY_DIR})
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    execute_process(COMMAND ${Python3_EXECUTABLE} -c "import yaml"
                    RESULT_VARIABLE OD_PRESET_YAML ERROR_QUIET)
    add_test(NAME check_fuzz_jobs COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/test_check_fuzz_jobs.py)
    if(OD_PRESET_YAML EQUAL 0)
        add_test(NAME ci_triggers COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/test_ci_triggers.py)
        set_tests_properties(ci_triggers PROPERTIES LABELS compiler_independent)
        add_test(NAME sticky_panel_candidates
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_LIST_DIR}/../presets/test_simple_config.py --sticky-draw
                         $<TARGET_FILE:od_panel_candidates_1_test>)
    else()
        message(WARNING "od: PyYAML is not importable by ${Python3_EXECUTABLE} — sticky_panel_candidates NOT registered.")
    endif()
    add_test(NAME lut_vectors_fresh
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/gen_lut_vectors.py --check)
    add_test(NAME refresh_modes_fresh
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_LIST_DIR}/../../panels/tools/gen_refresh_modes.py --check)
endif()

# display: the shared config-driven display path (od_display -> od_epd_cfg -> od_epd) from a
# stored config record to the bytes on a recorded panel bus, for every colour class, the real
# panel data in display_presets.inc, the boot screen and a config without drive packets.
add_executable(od_display_test display_test.c boot_key_stub.c ${OD_CLAIM_PANEL_SOURCES}
    ../../shared/core/od_display.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_compile_definitions(od_display_test PRIVATE OD_EPD_WITH_ASYNC=1 OD_EPD_WITH_CANDIDATE_ESC=1)
target_link_libraries(od_display_test od_shared)
add_test(NAME display COMMAND od_display_test)

# xfer_split: a SPLIT_HALVES upload through od_xfer into od_display on a recorded bus, under
# OD_XFER_SPLIT_HALVES=1 (ESP32's composition). od_xfer_panel_info_t changes size with the flag,
# so every unit that includes od_xfer_app.h is compiled again with it, ahead of od_shared.
add_library(od_xfer_split STATIC
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_direct.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_xfer_partial.c
    ${CMAKE_CURRENT_LIST_DIR}/../../shared/core/od_pipe.c)
target_include_directories(od_xfer_split PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_xfer_split PUBLIC OD_XFER_SPLIT_HALVES=1)
add_executable(od_xfer_split_test xfer_split_test.c boot_key_stub.c
    ../../shared/core/od_display.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_link_libraries(od_xfer_split_test od_xfer_split od_shared)
add_test(NAME xfer_split COMMAND od_xfer_split_test)

# ee02_spectra: the 7.09in dual-controller Spectra 6 on EE02 through 0x70/0x71/0x72 (raw and zlib)
# into od_display on a recorded bus, compared byte for byte with the lab firmware's init table,
# per-chip targeting and DTM halves; plus the 60 s BUSY cap. Same composition as xfer_split.
add_executable(od_ee02_spectra_test ee02_spectra_test.c boot_key_stub.c
    ../../shared/core/od_display.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_link_libraries(od_ee02_spectra_test od_xfer_split od_shared)
add_test(NAME ee02_spectra COMMAND od_ee02_spectra_test)
# The same suite with OD_EPD_LUT_BYTES raised to 1024 (the 0x20 register's ceiling on that
# controller): the multi-pass custom-waveform design of the EE02 report runs end to end. No target
# builds with this value; it is the evidence for a proposal, not a configuration.
add_executable(od_ee02_spectra_lut1k_test ee02_spectra_test.c boot_key_stub.c
    ../../shared/core/od_display.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_compile_definitions(od_ee02_spectra_lut1k_test PRIVATE OD_EPD_LUT_BYTES=1024u)
target_link_libraries(od_ee02_spectra_lut1k_test od_xfer_split od_shared)
add_test(NAME ee02_spectra_lut1k COMMAND od_ee02_spectra_lut1k_test)

# legacy_upload: what py-opendisplay 7.14.0 (no drive modes) sends for an upload -- 0x70/0x71/0x72
# compressed and not, and PIPE -- for one panel of every colour class, replayed into od_display:
# it must render through mode 0 exactly as mode 0 driven directly does
# (tests/vectors/legacy_uploads.inc, from gen_legacy_uploads.py). Same composition as xfer_split.
add_executable(od_legacy_upload_test legacy_upload_test.c boot_key_stub.c
    ../../shared/core/od_display.c
    ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c
    ../../shared/core/od_epd_lut.c
    ../../shared/core/od_cfg_index.c
    od_log_test_stub.c
    ${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c)
target_link_libraries(od_legacy_upload_test od_xfer_split od_shared)
add_test(NAME legacy_upload COMMAND od_legacy_upload_test)

# config: the parsed aggregate -- instance caps, the Firmware zero-key rule, string termination,
# and what a truncated blob leaves behind. Downstream of the pre-auth surface od_config_tlv
# guards, so the cases are the ones where a hostile blob still reaches storage.
#
# The zero-key case is the one to keep: Nordic and Silabs do not normalise it today, so this is
# the assertion that says the promotion settled the divergence rather than averaging it.
add_executable(od_config_test config_test.c)
target_link_libraries(od_config_test od_shared)
add_test(NAME config COMMAND od_config_test)

add_executable(od_config_debug_test config_test.c)
target_compile_definitions(od_config_debug_test PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)
target_link_libraries(od_config_debug_test od_config_log_debug od_shared)
add_test(NAME config_debug COMMAND od_config_debug_test)

# txq: the response queue, its capacity reservation and the drain, against a scripted radio.
#
# The cases that carry the weight are the ordering ones: RETRY must STOP a pass rather than skip
# past the entry (skipping reorders the wire), GONE must drop a whole tag while preserving the
# order of the survivors, and ERROR must retire exactly one entry -- retrying a permanent refusal
# is how a drain becomes a spin. Plus the reservation property the token exists for: one dispatch
# cannot spend another dispatch's capacity.
# od_txq.c logs its own drop line now; the stub keeps od_log.c out of the link. The suite's
# assertions still run through od_txq_app_dropped(), which stays live for BG22's sake.
add_executable(od_txq_test txq_test.c od_log_test_stub.c)
target_link_libraries(od_txq_test od_shared)
add_test(NAME txq COMMAND od_txq_test)

# DEBUG, deliberately, and od_rxq.c/od_log.c are compiled INTO the executable rather than taken
# from od_shared -- that archive is built at the default INFO, and a define applied only to the
# test TU would leave the code under test compiled at the other level (CLAUDE.md decision 12).
# It matters here because od_rxq.c's arrival line and both od_rxq_app.h predicates sit behind
# OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG: at INFO this suite would assert nothing about either
# and would link with the seam unimplemented. This is also the link proof that an APP_RXQ
# consumer supplies both functions.
add_executable(od_rxq_test rxq_test.c
    ../../shared/core/od_rxq.c
    ../../shared/core/od_log.c)
target_compile_definitions(od_rxq_test PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)
target_include_directories(od_rxq_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_rxq_test Threads::Threads)
add_test(NAME rxq COMMAND od_rxq_test)

# reply: the seal-or-plain decision, against a fake radio and a real SEC2 session.
#
# The property is not "does it encrypt" but "is confidentiality chosen by the CALL". The
# load-bearing cases are the ones where the bytes would mislead: a {0x00,cmd,0xFF} rejection, a
# TLS-LAN frame that must not be double-wrapped, and a claimed device with no session, whose
# response must become a NACK rather than cleartext.
add_executable(od_reply_test reply_test.c sec2_client_direct.c nvs_empty_test_stub.c)
target_link_libraries(od_reply_test od_session_fake)
add_test(NAME reply COMMAND od_reply_test)

# gate: one case per row of the SEC2 gating table and per od_sec2_open result, checking the WIRE
# BYTES and the outcome.
#
# The compiler already proves the od_sec2_open switch is exhaustive (od_gate.h explains the
# -Wswitch ratchet). What it cannot prove is that each member maps to the right action: FE goes
# out plaintext, F1-F3 go out sealed, the third bad tag ends the session, and a no-ack opcode
# draws SILENCE because the 0x81 NACK is fatal to the client's upload loop.
add_executable(od_gate_test gate_test.c sec2_client_direct.c nvs_empty_test_stub.c
    od_log_test_stub.c)
target_link_libraries(od_gate_test od_session_fake)
add_test(NAME gate COMMAND od_gate_test)

# config_read: CONFIG_READ as a resumable producer, driven against a queue that keeps filling.
#
# The property is NO TRUNCATION AND NO DUPLICATION UNDER BACKPRESSURE. The shipped handler emitted
# every chunk in one call and drained the ring between them, which only worked because it could
# block the loop task it ran on. The reassembly check is what makes a dropped or repeated chunk
# visible -- a count alone would not.
add_executable(od_config_read_test config_read_test.c od_log_test_stub.c
    sec2_client_direct.c nvs_empty_test_stub.c)
target_link_libraries(od_config_read_test od_session_fake)
add_test(NAME config_read COMMAND od_config_read_test)

# dispatch: the ordering in od_dispatch.h, which IS the specification.
#
# Every bug these guard against is an ordering bug with a specific consequence: reserve after the
# gate loses the gate's own FE/FF answer; reserve after the handler lets a handler mutate state it
# cannot then report; defer after decrypt advances the replay window so the re-dispatched frame is
# refused the second time; and a late producer-conflict check splices two configs into one
# CRC-valid read-back.
# The ordinary fixture remains INFO for route/corpus consumers. The ordering executable puts the
# DEBUG od_dispatch object first and captures records itself; the archive copy then stays unpulled.
add_library(od_session_fake_dispatch STATIC session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c)
target_link_libraries(od_session_fake_dispatch PUBLIC od_shared_dispatch_fixture OpenSSL::Crypto)
target_include_directories(od_session_fake_dispatch PUBLIC ${CMAKE_CURRENT_LIST_DIR})
add_library(od_session_fake_dispatch_silabs STATIC session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c)
target_link_libraries(od_session_fake_dispatch_silabs PUBLIC od_shared_dispatch_fixture_silabs
    OpenSSL::Crypto)
target_include_directories(od_session_fake_dispatch_silabs PUBLIC ${CMAKE_CURRENT_LIST_DIR})

# The session fake honours the same buffer rule as the production HALs (crypto_hal_contract).
add_executable(od_crypto_contract_fake crypto_hal_contract_test.c)
target_link_libraries(od_crypto_contract_fake od_session_fake_dispatch)
add_test(NAME crypto_hal_contract_fake COMMAND od_crypto_contract_fake)

add_executable(od_dispatch_test dispatch_test.c)
target_compile_definitions(od_dispatch_test PRIVATE OD_LOG_LEVEL=OD_LOG_DEBUG)
target_link_libraries(od_dispatch_test od_dispatch_log_debug od_session_fake_dispatch)
add_test(NAME dispatch COMMAND od_dispatch_test)

# The same ordering suite against BG22's actual shared ABI: 2 KB config buffer, three TX slots,
# and PIPE/PARTIAL/RXQ declined. This catches a capability define applied only to a test TU instead
# of to the shared objects whose routing and reservation table it changes.
add_library(od_session_fake_silabs STATIC session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c)
target_link_libraries(od_session_fake_silabs PUBLIC od_shared_silabs OpenSSL::Crypto)
target_include_directories(od_session_fake_silabs PUBLIC ${CMAKE_CURRENT_LIST_DIR})
add_executable(od_dispatch_silabs_test dispatch_test.c)
target_link_libraries(od_dispatch_silabs_test od_session_fake_dispatch_silabs)
add_test(NAME dispatch_silabs COMMAND od_dispatch_silabs_test)

# dispatch_route: the opcode map, one case per canonical opcode.
#
# Separate from od_dispatch_test because it asks a different question. That suite drives ONE opcode
# through the ordering; this one drives EVERY opcode through the map and records which hook ran.
# The map used to be a switch inside each target, where an opcode could be routed on one target and
# unknown on the other with nothing to say so -- and "unknown" is wire-visible, since it carries no
# activity stamp. A new opcode must fail here until its route and capability behaviour are chosen.
add_executable(od_dispatch_route_test dispatch_route_test.c od_log_test_stub.c)
target_link_libraries(od_dispatch_route_test od_session_fake_dispatch)
add_test(NAME dispatch_route COMMAND od_dispatch_route_test)

add_executable(od_dispatch_route_store_test dispatch_route_test.c od_log_test_stub.c
    session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c
    ${OD_SHARED_DISPATCH_FIXTURE_SOURCES})
target_compile_definitions(od_dispatch_route_store_test PRIVATE
    OD_CAP_STORE_INVENTORY=1 OD_STORE_REGISTRY=1)
target_include_directories(od_dispatch_route_store_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_dispatch_route_store_test OpenSSL::Crypto)
add_test(NAME dispatch_route_store COMMAND od_dispatch_route_store_test)

# core_reset: the shared half of a teardown -- transfer, producer, egress and session, in that
# order.
#
# The cases that carry weight are the negative ones: RX must NOT be in it (its producer differs per
# target, so a shared reset would race one and reorder the other), and the session must be torn
# down through od_sec2_disconnect() rather than zeroed, or its record keys stay in the HAL slots
# with nothing left naming them.
add_executable(od_core_reset_test core_reset_test.c od_xfer_app_test_stub.c od_log_test_stub.c
    od_nfc_app_test_stub.c sec2_client_direct.c nvs_empty_test_stub.c)
target_link_libraries(od_core_reset_test od_session_fake)
add_test(NAME core_reset COMMAND od_core_reset_test)

# sec2: the SEC2 claim, auth, record layer, whole values, gate and SEC_KEY, driven end to end
# through od_dispatch_frame() by tests/host/sec2_client.c -- which is NOT an
# independent implementation (its header says why). The primitives underneath are independent
# where it is possible: host AES (FIPS-197 checked below), RFC 4493 CMAC, generic RFC 3610 CCM
# and OpenSSL's P-256.
#
# What a green run does NOT prove: that PSA, mbedTLS or the Silabs CRYPTOACC driver is driven
# correctly, or anything about ECDH timing and stack. Those need the targets.
# session_fake is its own library because tests/fuzz/ links the SAME fake, so a fuzz finding
# reproduces here.
add_library(od_session_fake STATIC session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c)
target_link_libraries(od_session_fake PUBLIC od_shared OpenSSL::Crypto)
target_include_directories(od_session_fake PUBLIC ${CMAKE_CURRENT_LIST_DIR})

add_executable(od_esp32_secret_test esp32_secret_test.c ../../targets/esp32-idf/hal/od_hal_secret.c)
target_include_directories(od_esp32_secret_test PRIVATE fake_esp32 ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME esp32_secret COMMAND od_esp32_secret_test)

add_executable(od_nordic_secret_test nordic_secret_test.c ../../targets/nordic-zephyr/src/od_hal_secret.c)
target_include_directories(od_nordic_secret_test PRIVATE fake_nordic_records ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME nordic_secret COMMAND od_nordic_secret_test)
add_executable(od_nordic_settings_test nordic_settings_test.c od_log_test_stub.c
    ../../targets/nordic-zephyr/src/factory_config.c
    ../../targets/nordic-zephyr/src/od_settings.c ../../targets/nordic-zephyr/src/od_hal_nvs.c
    ../../targets/nordic-zephyr/src/od_hal_secret.c)
target_include_directories(od_nordic_settings_test PRIVATE fake_nordic_records
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_nordic_settings_test PRIVATE FACTORY_HAS_EMBED PM_MCUBOOT_SECONDARY_ID=1)
add_test(NAME nordic_settings COMMAND od_nordic_settings_test)
add_test(NAME nordic_settings_locked COMMAND od_nordic_settings_test locked)
add_test(NAME nordic_settings_malformed COMMAND od_nordic_settings_test malformed)

add_executable(od_silabs_secret_test silabs_secret_test.c fake_silabs/nvm3_fake.c
    ../../targets/efr32bg22-slc/od_hal_secret.c)
target_include_directories(od_silabs_secret_test PRIVATE fake_silabs ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME silabs_secret COMMAND od_silabs_secret_test)

add_executable(od_silabs_secret_claim_test silabs_secret_test.c fake_silabs/nvm3_fake.c
    ../../targets/efr32bg22-slc/od_hal_secret.c)
target_sources(od_silabs_secret_claim_test PRIVATE ../../shared/core/od_factory_reset.c
    ../../shared/core/od_sec2.c ../../shared/core/od_sec2_rec.c ../../shared/core/od_config_store.c)
target_compile_options(od_silabs_secret_claim_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_silabs_secret_claim_test PRIVATE -Wl,--gc-sections)
target_compile_definitions(od_silabs_secret_claim_test PRIVATE OD_CAP_BLE_CLAIM=1)
target_include_directories(od_silabs_secret_claim_test PRIVATE fake_silabs ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME silabs_secret_claim COMMAND od_silabs_secret_claim_test)

add_executable(od_sec2_test sec2_test.c session_fake.c od_log_test_stub.c
    ../../shared/core/od_core.c
    ../../shared/core/od_factory_reset.c
    ../../shared/core/od_claim_mode.c ../../shared/core/od_sec2.c ../../shared/core/od_dispatch.c ${OD_BLE_CLAIM_RUNTIME_SOURCES})
target_include_directories(od_sec2_test PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
od_ble_claim_profile(od_sec2_test)
target_compile_definitions(od_sec2_test PRIVATE OD_TEST_EXPECT_CLAIM=1 OD_CAP_READ_IDENT=1 OD_CAP_DRIVE_WRITE=1)
target_link_options(od_sec2_test PRIVATE ${spake2_wrap})
target_link_libraries(od_sec2_test od_session_fake_dispatch)
add_test(NAME sec2 COMMAND od_sec2_test)

add_executable(od_sec2_boolean_test sec2_test.c od_log_test_stub.c ../../shared/core/od_sec2.c)
target_link_libraries(od_sec2_boolean_test od_session_fake_dispatch)
add_test(NAME sec2_boolean COMMAND od_sec2_boolean_test)

# Explicit opt-out retains SEC2 login and storage recovery.
add_executable(od_sec2_recovery_test sec2_test.c session_fake.c od_log_test_stub.c
    ../../shared/core/od_core.c
    ../../shared/core/od_factory_reset.c
    ../../shared/core/od_claim_mode.c ../../shared/core/od_sec2.c ../../shared/core/od_dispatch.c ${OD_BLE_CLAIM_RUNTIME_SOURCES})
target_include_directories(od_sec2_recovery_test PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
set(OD_CAP_BLE_CLAIM_V2 OFF)
od_ble_claim_profile(od_sec2_recovery_test)
unset(OD_CAP_BLE_CLAIM_V2)
target_compile_definitions(od_sec2_recovery_test PRIVATE OD_TEST_EXPECT_CLAIM=0 OD_CAP_READ_IDENT=1)
target_link_libraries(od_sec2_recovery_test od_session_fake_dispatch)
add_test(NAME sec2_recovery COMMAND od_sec2_recovery_test)

add_test(NAME ble_claim_invalid_option COMMAND ${CMAKE_COMMAND} -DOD_CAP_BLE_CLAIM_V2=OF
    -P ${CMAKE_CURRENT_LIST_DIR}/ble_claim_invalid_option.cmake)
set_tests_properties(ble_claim_invalid_option PROPERTIES
    PASS_REGULAR_EXPRESSION "Invalid OD_CAP_BLE_CLAIM_V2 value 'OF'")
add_test(NAME ble_claim_empty_sysbuild_option COMMAND ${CMAKE_COMMAND} -Dzephyr_OD_CAP_BLE_CLAIM_V2=
    -P ${CMAKE_CURRENT_LIST_DIR}/../../targets/nordic-zephyr/zephyr/sysbuild.cmake)
add_test(NAME ble_claim_empty_global_sysbuild_option COMMAND ${CMAKE_COMMAND} -DOD_CAP_BLE_CLAIM_V2=
    -P ${CMAKE_CURRENT_LIST_DIR}/../../targets/nordic-zephyr/zephyr/sysbuild.cmake)
set_tests_properties(ble_claim_empty_sysbuild_option ble_claim_empty_global_sysbuild_option PROPERTIES
    PASS_REGULAR_EXPRESSION "Invalid OD_CAP_BLE_CLAIM_V2 value ''")

# STORE inventory extends the transmit reservation, so its producers and consumers
# must all use the same profile in both SEC2 and claim/reset fixtures.
add_library(od_shared_slideshow_fixture STATIC ${OD_SHARED_DISPATCH_FIXTURE_SOURCES})
target_include_directories(od_shared_slideshow_fixture PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_shared_slideshow_fixture PUBLIC
    OD_STORE_SLIDESHOW=1 OD_CAP_STORE_INVENTORY=1 OD_STORE_REGISTRY=1)
add_executable(od_sec2_slideshow_test sec2_test.c od_log_test_stub.c
    ../../shared/core/od_core.c
    ../../shared/core/od_factory_reset.c
    ../../shared/core/od_claim_mode.c ../../shared/core/od_sec2.c ../../shared/core/od_dispatch.c ${OD_BLE_CLAIM_RUNTIME_SOURCES}
    session_fake.c sec2_client.c sec2_client_dispatch.c aes128.c)
target_include_directories(od_sec2_slideshow_test PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
target_compile_definitions(od_sec2_slideshow_test PRIVATE OD_CAP_BLE_CLAIM=1 OD_CAP_BLE_CLAIM_V2=1
    OD_PURGE_REWRITES_STORAGE=1)
target_link_options(od_sec2_slideshow_test PRIVATE ${spake2_wrap})
target_link_libraries(od_sec2_slideshow_test od_shared_slideshow_fixture OpenSSL::Crypto)
add_test(NAME sec2_slideshow COMMAND od_sec2_slideshow_test)

# cfg_policy: the SEC2 config policy over real od_sec2 + od_config_store, checked against
# py-opendisplay's independent vectors (tests/host/fixtures/sec2_vectors.json -- not tests/vectors/, which holds only wire-corpus
# files -- copied verbatim from
# py-opendisplay v3/py f02e380 tests/fixtures) and the branches they do not reach.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(OD_SEC2_VEC_INC ${CMAKE_CURRENT_BINARY_DIR}/sec2_vectors.inc)
add_custom_command(
    OUTPUT ${OD_SEC2_VEC_INC}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/gen_sec2_vectors.py
            ${CMAKE_CURRENT_LIST_DIR}/fixtures/sec2_vectors.json ${OD_SEC2_VEC_INC}
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/gen_sec2_vectors.py ${CMAKE_CURRENT_LIST_DIR}/fixtures/sec2_vectors.json
    VERBATIM)
foreach(suffix IN ITEMS "" "_silabs")
    set(target od_cfg_policy${suffix}_test)
    add_executable(${target} cfg_policy_test.c od_log_test_stub.c ${OD_SEC2_VEC_INC})
    target_sources(${target} PRIVATE ../../shared/core/od_cfg_policy.c
        ${OD_SHARED_SOURCES_APP_STORE_REGISTRY} ${OD_SHARED_SOURCES_APP_FLASH_RECORD})
    target_compile_definitions(${target} PRIVATE OD_STORE_REGISTRY=1 OD_STORE_CONFIG_BINDINGS=1)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(${target} od_session_fake${suffix})
    add_test(NAME cfg_policy${suffix} COMMAND ${target})
endforeach()

# cfg_policy_core: the same policy compiled with OD_SEC2=0 (a "Core" build, Q14).
add_executable(od_cfg_policy_core_test cfg_policy_core_test.c od_log_test_stub.c
    nvs_empty_test_stub.c ../../shared/core/od_cfg_policy.c)
target_compile_definitions(od_cfg_policy_core_test PRIVATE OD_SEC2=0)
target_link_libraries(od_cfg_policy_core_test od_shared)
add_test(NAME cfg_policy_core COMMAND od_cfg_policy_core_test)

# Config commits through the Nordic handlers with the real image-store admission and PRELOAD.
foreach(profile IN ITEMS admission bindings_admission)
    set(target od_cfg_policy_${profile}_test)
    add_executable(${target} cfg_policy_admission_test.c od_log_test_stub.c
        ../../shared/core/od_cfg_policy.c
        ../../shared/core/od_cfg_index.c
        ../../shared/core/od_cmd_flash.c
        ../../shared/core/od_config.c
        ../../shared/core/od_config_log.c
        ../../shared/core/od_config_store.c
        ../../shared/core/od_config_tlv.c
        ../../targets/nordic-zephyr/src/od_cmd_config.c)
    target_include_directories(${target} PRIVATE
        ${OD_SHARED_INCLUDE_DIRS} ../../targets/nordic-zephyr/src fake_zephyr)
    target_compile_definitions(${target} PRIVATE OD_CAP_IMGSTORE=1 OD_SEC2=0)
    target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${target} PRIVATE -Wl,--gc-sections)
    add_test(NAME cfg_policy_${profile} COMMAND ${target})
endforeach()
target_sources(od_cfg_policy_bindings_admission_test PRIVATE
    ${OD_SHARED_SOURCES_APP_STORE_REGISTRY} ${OD_SHARED_SOURCES_APP_FLASH_RECORD})
target_compile_definitions(od_cfg_policy_bindings_admission_test PRIVATE
    OD_STORE_REGISTRY=1 OD_STORE_CONFIG_BINDINGS=1)

add_executable(od_ble_claim_test ble_claim_test.c ${OD_BLE_CLAIM_SOURCE})
target_include_directories(od_ble_claim_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME ble_claim COMMAND od_ble_claim_test)
add_test(NAME ble_claim_dispatch COMMAND od_sec2_test dispatch)
add_test(NAME ble_claim_service COMMAND od_sec2_test service)

# claim_mode: od_security_boot, the boot history (gesture + five-cycle factory reset), the claim
# session and the factory reset with a power cut at every storage mutation, over the real od_sec2,
# od_cfg_policy and od_config_store. Its own secret store, medium and inert crypto.
add_executable(od_claim_mode_test claim_mode_test.c od_log_test_stub.c
    ../../shared/core/od_advert_state.c)
# od_advert_state.c is the APP_IDENT tier: it takes the target's OD_IDENT_TARGET like od_cmd_ident.c.
target_compile_definitions(od_claim_mode_test PRIVATE OD_IDENT_TARGET=OD_IDENT_TARGET_ESP32)
target_link_libraries(od_claim_mode_test od_shared)
add_test(NAME claim_mode COMMAND od_claim_mode_test)
add_executable(od_claim_mode_slideshow_test claim_mode_test.c od_log_test_stub.c
    ../../shared/core/od_advert_state.c)
target_compile_definitions(od_claim_mode_slideshow_test PRIVATE OD_IDENT_TARGET=OD_IDENT_TARGET_ESP32)
target_link_libraries(od_claim_mode_slideshow_test od_shared_slideshow_fixture)
add_test(NAME claim_mode_slideshow COMMAND od_claim_mode_slideshow_test)

foreach(profile IN ITEMS reset reset_slideshow)
    set(target od_claim_store_${profile}_test)
    add_executable(${target} claim_mode_test.c od_log_test_stub.c
        ../../shared/core/od_claim_mode.c
        ../../shared/core/od_sec2.c
        ../../shared/core/od_advert_state.c
        ../../shared/core/od_factory_reset.c
        ../../shared/core/od_store_reset.c
        ../../shared/core/od_store_registry.c
        ../../shared/core/od_txq.c)
    target_compile_definitions(${target} PRIVATE OD_IDENT_TARGET=OD_IDENT_TARGET_ESP32
        OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_INVENTORY=1 OD_STORE_REGISTRY=1
        OD_STORE_REGISTRY_SD=1)
    target_link_options(${target} PRIVATE -Wl,--wrap=od_sec2_session_snapshot)
    target_link_libraries(${target} od_shared)
    if(profile STREQUAL "reset_slideshow")
        target_sources(${target} PRIVATE ../../shared/core/od_slideshow_sources.c)
        target_compile_definitions(${target} PRIVATE OD_STORE_SLIDESHOW=1 OD_STORE_SLIDESHOW_CAPACITY=3)
    endif()
    add_test(NAME claim_store_${profile} COMMAND ${target})
endforeach()

# The same suite with the counter ceiling at 5, so exhaustion is reachable: od_sec2.c is compiled
# into the executable with the override, ahead of the archive copy.
add_executable(od_sec2_ctr_test sec2_ctr_test.c od_log_test_stub.c ../../shared/core/od_sec2.c)
target_compile_definitions(od_sec2_ctr_test PRIVATE OD_SEC2_TEST_CTR_MAX=5u)
target_link_libraries(od_sec2_ctr_test od_session_fake_dispatch)
add_test(NAME sec2_ctr COMMAND od_sec2_ctr_test)

# nonce_window: the H->D replay window, differential against a brute-force seen-set model.
add_executable(od_nonce_window_test nonce_window_test.c)
target_include_directories(od_nonce_window_test PRIVATE ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME nonce_window COMMAND od_nonce_window_test)

# aes128: FIPS-197 known-answer vectors for the host AES core (tests/host/aes128.c).
#
# TEST SUPPORT, not a shared/ module -- but it is registered, and deliberately, because it is the
# foundation every SEC2 expectation is computed on: the KDF, the transcripts' tags and every CCM
# tag come out of od_test_aes128_encrypt() via session_fake.c. If it were wrong the sec2 suite
# would still agree with itself and prove nothing, so its vectors are the standard's own rather than
# values this implementation produced.
#
# Never linked into firmware: the targets use mbedTLS and PSA. It is not constant time.
add_executable(od_aes128_test aes128_test.c aes128.c)
add_test(NAME aes128 COMMAND od_aes128_test)

# advert: the 16-byte MSD encoder. DIFFERENTIAL -- the test carries an independent
# transcription of the shipped Zephyr/Silabs byte assembly and sweeps both encoders over the
# input space, because this is a promotion of bytes three targets already broadcast. A vector
# table derived from the new code would prove only self-consistency.
#
# What a green run does NOT prove: that any target calls it yet. All three still build their
# own copy; this pins the bytes so those swaps are mechanical.
add_executable(od_advert_test advert_test.c)
target_link_libraries(od_advert_test od_shared)
add_test(NAME advert COMMAND od_advert_test)

# watchdog: strike counting, safe mode, the retained-byte layout and breadcrumb caching, driven
# against a fake retained store and a fake WDT. SCAFFOLD -- no target implements od_hal_wdt.h
# yet, so a green run here says the policy is right, NOT that any device is protected.
#
# The boot-loop cases carry the weight. A watchdog that cannot escape a boot loop is worse than
# no watchdog: the device never advertises, is unreachable over BLE/DFU, and flattens its
# battery faster than if it had simply hung.
add_executable(od_watchdog_test watchdog_test.c)
target_link_libraries(od_watchdog_test od_shared)
add_test(NAME watchdog COMMAND od_watchdog_test)

# nordic_crash: a crash restarts a Nordic display and counts as a strike, through the target's own
# reset code and the shared watchdog policy.
add_executable(od_nordic_crash_test nordic_crash_test.c
    ../../targets/nordic-zephyr/src/od_hal_wdt.c)
target_include_directories(od_nordic_crash_test PRIVATE
    fake_nordic_wdt ../../targets/nordic-zephyr/src)
target_link_libraries(od_nordic_crash_test od_shared)
add_test(NAME nordic_crash COMMAND od_nordic_crash_test)

# esp32_crash: the same for an ESP32, whose reset cause names the crash.
add_executable(od_esp32_crash_test esp32_crash_test.c
    ../../targets/esp32-idf/hal/od_hal_wdt.c)
target_include_directories(od_esp32_crash_test PRIVATE fake_esp32)
target_link_libraries(od_esp32_crash_test od_shared)
add_test(NAME esp32_crash COMMAND od_esp32_crash_test)

# --------------------------------------------------------------------------------------------
# TARGET HAL suites. These compile PRODUCTION target sources against fake vendor APIs, which is
# the point: the defects they cover are lifecycle defects -- which key id is destroyed, whether a
# failure propagates -- and a test that re-implements the logic proves only that the copy agrees
# with itself. fake_psa/ is on the include path of these binaries ONLY; it is not visible to
# shared/ or to any target build.
add_library(od_fake_psa STATIC fake_psa/fake_psa.c)
target_include_directories(od_fake_psa PUBLIC ${CMAKE_CURRENT_LIST_DIR}/fake_psa)

# nordic_crypto_slot: the prepared-key slot lifecycle in the Nordic PSA HAL. The case that matters
# is the injected destroy failure -- not reproducible on a board, and the one that used to latch
# the slot ready-but-unusable until reboot, leaving the device unable to re-authenticate.
add_executable(od_nordic_crypto_slot_test
    nordic_crypto_slot_test.c
    ../../targets/nordic-zephyr/src/od_hal_crypto.c)
target_include_directories(od_nordic_crypto_slot_test PRIVATE
    ../../targets/nordic-zephyr/src)
target_link_libraries(od_nordic_crypto_slot_test od_shared od_fake_psa)
add_test(NAME nordic_crypto_slot COMMAND od_nordic_crypto_slot_test)

add_executable(od_nordic_spake2_test nordic_spake2_test.c
    ../../targets/nordic-zephyr/src/od_p256_oberon.c ${OD_BEARSSL_DIR}/src/codec/ccopy.c)
target_include_directories(od_nordic_spake2_test PRIVATE fake_oberon
    ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
target_link_options(od_nordic_spake2_test PRIVATE -Wl,--wrap=br_wipe)
add_test(NAME nordic_spake2 COMMAND od_nordic_spake2_test)

# crypto_hal_contract: the od_hal_crypto.h buffer rule (never NULL, even for an empty plaintext)
# against the Nordic and BG22 production PSA HALs and against the session fake.
add_executable(od_crypto_contract_nordic crypto_hal_contract_test.c
    ../../targets/nordic-zephyr/src/od_hal_crypto.c)
target_include_directories(od_crypto_contract_nordic PRIVATE ../../targets/nordic-zephyr/src)
target_compile_definitions(od_crypto_contract_nordic PRIVATE OD_CONTRACT_STUB_LOG=1)
target_link_libraries(od_crypto_contract_nordic od_shared od_fake_psa)
add_test(NAME crypto_hal_contract_nordic COMMAND od_crypto_contract_nordic)
add_executable(od_crypto_contract_bg22 crypto_hal_contract_test.c
    ../../targets/efr32bg22-slc/od_hal_crypto.c)
target_include_directories(od_crypto_contract_bg22 PRIVATE ../../targets/efr32bg22-slc)
target_compile_definitions(od_crypto_contract_bg22 PRIVATE OD_BG22_DIAG=0)
target_link_libraries(od_crypto_contract_bg22 od_shared od_fake_psa)
add_test(NAME crypto_hal_contract_bg22 COMMAND od_crypto_contract_bg22)

add_executable(od_esp_spake2_test esp_spake2_test.c
    ../../targets/esp32-idf/hal/od_p256_mbedtls.c)
target_include_directories(od_esp_spake2_test PRIVATE fake_esp ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME esp_spake2 COMMAND od_esp_spake2_test)

# esp_crypto_random: the ESP32 RNG arm, which feeds the SEC2 handshake nonces. od_sec2's rule is
# that a device never sends a nonce from a failed draw, and that rule is unenforceable while the
# backend cannot report failure.
add_executable(od_esp_crypto_random_test
    esp_crypto_random_test.c
    od_log_test_stub.c
    ../../targets/esp32-idf/hal/od_hal_crypto_random.c)
target_include_directories(od_esp_crypto_random_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_esp)
target_link_libraries(od_esp_crypto_random_test od_shared od_fake_psa)
add_test(NAME esp_crypto_random COMMAND od_esp_crypto_random_test)

# nordic_sec2_app: the SEC2 uid, which is WIRE-VISIBLE -- it is the KDF context of every key, so
# a different byte selection is a different device to every host. Expectations are hand-written.
add_executable(od_nordic_sec2_app_test
    nordic_sec2_app_test.c
    ../../targets/nordic-zephyr/src/od_hal_radio.c
    ../../targets/nordic-zephyr/src/od_sec2_app.c
    ../../targets/nordic-zephyr/src/od_boot_render_gate.c
    ../../shared/core/od_advert_state.c)
target_compile_definitions(od_nordic_sec2_app_test PRIVATE OD_IDENT_TARGET=OD_IDENT_TARGET_NRF54
    OD_TEST_NORDIC_RADIO=1 OD_CAP_BLE_CLAIM_V2=1)
target_include_directories(od_nordic_sec2_app_test PRIVATE
    ../../targets/nordic-zephyr/src
    ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr)
target_link_libraries(od_nordic_sec2_app_test od_shared)
add_test(NAME nordic_sec2_app COMMAND od_nordic_sec2_app_test)

# nordic_idle_link: a silent host loses the link after two minutes. Compile what opendisplay_ble.c
# does with the link without pulling the Bluetooth stack into the host build.
string(REGEX MATCH "#define OD_BLE_IDLE_TIMEOUT_MS[^\n]*\n" nordic_idle_link "${nordic_ble_source}")
foreach(function IN ITEMS opendisplay_ble_stamp_activity od_claim_app_link_id od_sec2_app_close od_smp_allowed smp_guard
                          connected disconnected idle_link_service opendisplay_ble_process
                          od_claim_app_rebase od_claim_app_teardown_pending)
    string(REGEX MATCH "\n[a-z][a-z0-9_ ]* ${function}[(][^\n]*(\n[ \t][^\n]*)*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
        nordic_body "${nordic_ble_source}")
    if(NOT nordic_body)
        message(FATAL_ERROR "nordic_idle_link could not extract ${function}() from ${nordic_ble}")
    endif()
    string(APPEND nordic_idle_link "${nordic_body}\n")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nordic_idle_link.inc CONTENT "${nordic_idle_link}")
add_executable(od_nordic_idle_link_test nordic_idle_link_test.c od_log_test_stub.c
    ../../shared/core/od_cmd.c
    ../../shared/core/od_rxq.c
    ../../targets/nordic-zephyr/src/od_smp_lock.c
    ../../targets/nordic-zephyr/src/opendisplay_pipe.c)
target_include_directories(od_nordic_idle_link_test PRIVATE fake_zephyr ${CMAKE_CURRENT_BINARY_DIR}
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_nordic_idle_link_test PRIVATE -Wno-unused-parameter)
add_test(NAME nordic_idle_link COMMAND od_nordic_idle_link_test)

# nordic_update: who may use the SMP service of opendisplay_ble.c, and what a claim leaves of an update.
set(nordic_update "")
foreach(function IN ITEMS od_smp_allowed smp_guard smp_drop_partial od_smp_sync dfu_work_handler smp_lock_service
                          unmark_update od_claim_app_update_hold)
    string(REGEX MATCH "\n[a-z][a-z0-9_ ]* ${function}[(][^;\n]*(\n[ \t][^\n]*)*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
        nordic_body "${nordic_ble_source}")
    if(NOT nordic_body)
        message(FATAL_ERROR "nordic_update could not extract ${function}() from ${nordic_ble}")
    endif()
    string(APPEND nordic_update "${nordic_body}\n")
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nordic_update.inc CONTENT "${nordic_update}")
add_executable(od_nordic_update_test nordic_update_test.c od_log_test_stub.c
    ../../targets/nordic-zephyr/src/od_smp_lock.c)
target_include_directories(od_nordic_update_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_nordic_update_test PRIVATE -Wno-unused-parameter)
add_test(NAME nordic_update COMMAND od_nordic_update_test)

# nordic_config_parser: the loop thread publishes one derived security byte only after a config
# load completes; the BT RX thread's debug predicate reads that byte instead of the mutable
# aggregate. Production parser and predicate are both compiled here.
add_executable(od_nordic_config_parser_test
    nordic_config_parser_test.c
    ../../targets/nordic-zephyr/src/opendisplay_config_parser.c
    ../../targets/nordic-zephyr/src/od_rxq_app.c)
target_include_directories(od_nordic_config_parser_test PRIVATE
    ../../targets/nordic-zephyr/src)
target_link_libraries(od_nordic_config_parser_test od_session_fake)
add_test(NAME nordic_config_parser COMMAND od_nordic_config_parser_test)

# nordic_cmd_device: what this target's device commands ANSWER, which dispatch_route_test cannot
# see -- that suite replaces every hook with a recorder, so it proves routing and nothing about
# behaviour. Two answers here were decided deliberately and had no other coverage: 0x52's
# unsupported NACK (a C11 wire change) and 0x53's deliberate silence. 0x43 is included because
# ESP32 answered nothing to it from C8 to C11.2 and no suite noticed.
add_executable(od_nordic_cmd_device_test
    nordic_cmd_device_test.c
    ../../targets/nordic-zephyr/src/od_cmd_device.c)
target_include_directories(od_nordic_cmd_device_test PRIVATE
    ../../targets/nordic-zephyr/src
    ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr)
target_link_libraries(od_nordic_cmd_device_test od_shared)
add_test(NAME nordic_cmd_device COMMAND od_nordic_cmd_device_test)

# The same handlers with the carrier flash built in: deep sleep waits for that part's idle.
add_executable(od_nordic_cmd_device_carrier_test
    nordic_cmd_device_test.c
    ../../targets/nordic-zephyr/src/od_cmd_device.c)
target_include_directories(od_nordic_cmd_device_carrier_test PRIVATE
    ../../targets/nordic-zephyr/src
    ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr)
target_compile_definitions(od_nordic_cmd_device_carrier_test PRIVATE CONFIG_OD_CARRIER_NOR=1
    CONFIG_BOOTLOADER_MCUBOOT=1)
target_link_libraries(od_nordic_cmd_device_carrier_test od_shared)
add_test(NAME nordic_cmd_device_carrier COMMAND od_nordic_cmd_device_carrier_test)

# --------------------------------------------------------------------------------------------
# dispatch_corpus: tests/vectors/dispatch.json replayed through the production od_dispatch_frame().
#
# This is the OTHER END of a contract that has only ever been checked from one side.
# replay_vectors.py drives the same corpus through py-opendisplay's public API and says outright
# that firmware replies are "never checkable here" (replay_vectors.py:18) -- so every h2d
# expect.reply has been unchecked against firmware since the corpus was authored. Same file, same
# vectors, the device side.
#
# The table is GENERATED into the build directory and never committed: a checked-in copy is the
# second corpus TEST_OWNERSHIP.md forbids, and it permits a stale green. Regenerating depends on the
# JSON, so editing a vector rebuilds the table.
# REQUIRED, not optional. A warning here used to leave the schema gate, both corpus executables and
# the bench test out of a build that still configured and reported green -- which is the whole
# C12 firmware-reply and bench coverage vanishing without a failure. That is the "a skip is not a
# pass" rule of tools/check.sh, applied where it was quietly not.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
if(Python3_FOUND)
    set(OD_VEC_TOOL ${CMAKE_CURRENT_LIST_DIR}/vectors_tool.py)
    set(OD_VEC_DIR  ${CMAKE_CURRENT_LIST_DIR}/../vectors)
    set(OD_VEC_INC  ${CMAKE_CURRENT_BINARY_DIR}/generated/dispatch_vectors.inc)
    # CONFIGURE_DEPENDS: without it a vector file added after configuration is seen by the runtime
    # schema check but absent from the already-generated table, so the two halves disagree about
    # what the corpus is.
    file(GLOB OD_VEC_JSON CONFIGURE_DEPENDS ${OD_VEC_DIR}/*.json)
    add_custom_command(
        OUTPUT ${OD_VEC_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
        COMMAND ${Python3_EXECUTABLE} ${OD_VEC_TOOL} --emit ${OD_VEC_DIR} ${OD_VEC_INC}
        DEPENDS ${OD_VEC_TOOL} ${OD_VEC_JSON}
        COMMENT "od: generating the dispatch vector table from tests/vectors/")
    add_custom_target(od_vectors_generated DEPENDS ${OD_VEC_INC})

    # The schema gate, as its own test: a malformed or under-specified vector must fail loudly
    # rather than be silently dropped by whatever consumes it next.
    # --audit, not --check: the corpus-wide invariants (exact counts, and the paired vectors that
    # must not drift apart) belong to THE corpus, and only the real one.
    add_test(NAME vectors_schema
             COMMAND ${Python3_EXECUTABLE} ${OD_VEC_TOOL} --audit ${OD_VEC_DIR})

    # ONE runner source, THREE executables. od_cmd_app_* is static link-time composition, so
    # profiles cannot share a binary -- and the answer to that is emphatically not a runtime
    # registry. Each executable resolves the seam once.
    #
    # Only the runner sees the generated table. A profile gets corpus_runner.h, which exposes
    # semantic knobs and no expected bytes: a fake that could read expect.reply would make the
    # corpus its own oracle, and every vector would pass while proving nothing.
    # THE GENERATED DIRECTORY GOES ON ONE SOURCE, not the target. target_include_directories()
    # applies to every source in the target, so the profiles and fakes could reach
    # dispatch_vectors.inc and consult the answers -- the anti-oracle property was documented and
    # not enforced. A source-level property scopes it to the runner, which is the only translation
    # unit entitled to see an expectation.
    set_source_files_properties(corpus_runner.c PROPERTIES
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_BINARY_DIR}/generated)

    # od_nfc.c is compiled in HERE at OD_CAP_NFC=0 rather than stubbed. The capability-off vector
    # claims shared/core/od_nfc.c emits nothing, and a handwritten stub agreeing with that claim
    # would leave a regression in the real off arm green -- the fake would be its own oracle. The
    # off arm needs no seam fake because it references no seam.
    add_executable(od_dispatch_corpus_portable_test
        corpus_runner.c
        corpus_profile_portable.c
        od_log_test_stub.c
        ../../shared/core/od_nfc.c
        ${OD_VEC_INC})
    # PER-TARGET, not per-source: set_source_files_properties is DIRECTORY-scoped, so setting the
    # capability on this path would compile od_nfc.c capability-off for every target in this file
    # that also builds it -- including od_nfc_test and the shared archive.
    target_compile_definitions(od_dispatch_corpus_portable_test PRIVATE OD_CAP_NFC=0)
    target_link_libraries(od_dispatch_corpus_portable_test od_session_fake_dispatch)
    add_dependencies(od_dispatch_corpus_portable_test od_vectors_generated)
    add_test(NAME dispatch_corpus_portable COMMAND od_dispatch_corpus_portable_test)

    # The second executable, and the one whose green means "the firmware emits these bytes". It
    # defines no hook of its own: every od_cmd_app_* comes from Nordic's production command
    # translation units, compiled against fake drivers. That follows the rule the target lifecycle
    # suites already set -- compile the production source, never a transcription.
    add_executable(od_dispatch_corpus_nordic_test
        corpus_runner.c
        corpus_profile_nordic.c
        fake_nordic/fake_nordic.c
        ../../targets/nordic-zephyr/src/od_cmd_device.c
        ../../targets/nordic-zephyr/src/od_cmd_config.c
        ../../targets/nordic-zephyr/src/od_cmd_reply.c
        ../../targets/nordic-zephyr/src/od_inflate_app.c
        nvs_empty_test_stub.c
        ${OD_VEC_INC})
    target_include_directories(od_dispatch_corpus_nordic_test PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_nordic
        ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr
        ../../targets/nordic-zephyr/src)
    # The build SHA is a COMPILE-TIME macro on this target, not a runtime knob like the version and
    # patch fields -- so the vector that pins the current 0x43 answer needs it defined here, on
    # this executable only. Setting it globally would reach the other Nordic suites, which
    # deliberately run against the default placeholder.
    target_compile_definitions(od_dispatch_corpus_nordic_test PRIVATE SHA="1a2b3c4d")
    target_compile_options(od_dispatch_corpus_nordic_test PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
    target_link_libraries(od_dispatch_corpus_nordic_test od_session_fake)
    add_dependencies(od_dispatch_corpus_nordic_test od_vectors_generated)
    add_test(NAME dispatch_corpus_nordic COMMAND od_dispatch_corpus_nordic_test)

    # The tag fake behind od_nfc_app.h, and its own contract. Compiled now, before step 3's shared
    # machine exists, so a broken seam or knob surfaces here rather than inside the first suite
    # built on it.
    add_library(od_fake_nfc_tag STATIC fake_nfc_tag.c)
    target_include_directories(od_fake_nfc_tag PUBLIC ${CMAKE_CURRENT_LIST_DIR})
    target_link_libraries(od_fake_nfc_tag PUBLIC od_shared)

    add_executable(od_nfc_fake_test nfc_fake_test.c)
    target_link_libraries(od_nfc_fake_test od_fake_nfc_tag)
    add_test(NAME nfc_fake COMMAND od_nfc_fake_test)

    # nfc: the shared 0x0083 machine at OD_CAP_NFC=1, over the programmable tag.
    # This suite captures the shared lifecycle records exactly as well as exercising the wire
    # machine, so it supplies _od_log itself.
    add_executable(od_nfc_test nfc_test.c sec2_client_direct.c nvs_empty_test_stub.c)
    target_link_libraries(od_nfc_test od_fake_nfc_tag od_session_fake)
    add_test(NAME nfc COMMAND od_nfc_test)

    # nfc_off: the same machine at OD_CAP_NFC=0. od_nfc.c is compiled INTO the executable rather
    # than taken from od_shared, because neither shared archive carries this profile -- od_shared is
    # capability-on and od_shared_silabs is BG22, which has NFC. Defining OD_CAP_NFC=0 on an
    # executable that linked a capability-on archive would prove nothing and still pass.
    add_executable(od_nfc_off_test nfc_off_test.c ../../shared/core/od_nfc.c)
    target_compile_definitions(od_nfc_off_test PRIVATE OD_CAP_NFC=0)
    target_link_libraries(od_nfc_off_test od_session_fake)
    add_test(NAME nfc_off COMMAND od_nfc_off_test)

    # nordic_nfc: the 0x0083 length bounds, against Nordic's production handler over fake drivers.
    # Focused rather than a corpus vector because what it asserts is that a refused frame reached
    # NO TAG SINK -- an absence the wire bytes cannot show.
    add_executable(od_nordic_nfc_test
        nordic_nfc_test.c
        sec2_client_direct.c
        nvs_empty_test_stub.c
        fake_nordic/fake_nordic.c
        ../../targets/nordic-zephyr/src/od_cmd_reply.c)
    target_include_directories(od_nordic_nfc_test PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_nordic
        ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr
        ../../targets/nordic-zephyr/src)
    target_link_libraries(od_nordic_nfc_test od_session_fake)
    add_test(NAME nordic_nfc COMMAND od_nordic_nfc_test)

    # The BG22 production hooks, compiled with the same 2 KiB/three-slot/no-PIPE ABI as the target.
    # Only the vendor drivers beneath them are faked; reply bytes still come from od_cmd_silabs.c.
    add_executable(od_dispatch_corpus_silabs_test
        corpus_runner.c
        corpus_profile_silabs.c
        imgstore_app_test_stub.c
        drive_display_test_stub.c
        spi_raw_display_test_stub.c
        fake_silabs/fake_silabs.c
        ../../targets/efr32bg22-slc/od_cmd_drive.c
        ../../shared/core/od_cmd_spi_raw.c
        ../../targets/efr32bg22-slc/od_cmd_silabs.c
        ../../targets/efr32bg22-slc/od_link_policy.c
        ../../shared/core/od_cmd_ident.c
        ../../shared/core/od_cfg_index.c
        nvs_empty_test_stub.c
        ../../targets/efr32bg22-slc/od_inflate_app.c
        ${OD_VEC_INC})
    target_include_directories(od_dispatch_corpus_silabs_test PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
        ../../targets/efr32bg22-slc)
    target_compile_definitions(od_dispatch_corpus_silabs_test PRIVATE
        OD_IDENT_TARGET=OD_IDENT_TARGET_SILABS
        OPENDISPLAY_BUILD_ID="1a2b3c4d")
    target_link_libraries(od_dispatch_corpus_silabs_test od_session_fake_silabs)
    add_dependencies(od_dispatch_corpus_silabs_test od_vectors_generated)
    add_test(NAME dispatch_corpus_silabs COMMAND od_dispatch_corpus_silabs_test)

    # Target-specific failure policy: production BGAPI transport + production command hooks over
    # scripted vendor drivers. This is separate from the corpus because ordering, time and driver
    # failures are state assertions rather than wire fixtures.
    set(silabs_transport_sources
        imgstore_app_test_stub.c
        drive_display_test_stub.c
        spi_raw_display_test_stub.c
        fake_silabs/fake_silabs.c
        fake_silabs/fake_silabs_bgapi.c
        ../../targets/efr32bg22-slc/od_cmd_drive.c
        ../../shared/core/od_cmd_spi_raw.c
        ../../targets/efr32bg22-slc/od_cmd_silabs.c
        ../../targets/efr32bg22-slc/od_link_policy.c
        ../../shared/core/od_cmd_ident.c
        ../../shared/core/od_cfg_index.c
        nvs_empty_test_stub.c
        ../../targets/efr32bg22-slc/od_inflate_app.c
        ../../targets/efr32bg22-slc/opendisplay_pipe.c
        ../../targets/efr32bg22-slc/od_hal_radio.c)
    # The connection limit is part of the event layer, which needs the vendor stack. Take it alone.
    set(silabs_ble ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/efr32bg22-slc/opendisplay_ble.c)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${silabs_ble})
    file(READ ${silabs_ble} silabs_ble_source)
    string(REGEX MATCH "#define OD_MAX_CONNECTION_MS[^\n]*\n" limit_ms "${silabs_ble_source}")
    string(REGEX MATCH "\nvoid opendisplay_ble_stamp_activity[(]void[)]\n[{]\n(  [^\n]*\n)*[}]\n"
        limit_restart "${silabs_ble_source}")
    string(REGEX MATCH "\n  if [(]g_connection != 0xFFu\n(    [^\n]*\n)*  [}]\n"
        limit_check "${silabs_ble_source}")
    if(NOT limit_ms OR NOT limit_restart OR NOT limit_check)
        message(FATAL_ERROR "silabs_fault could not extract the connection limit from ${silabs_ble}")
    endif()
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/silabs_connection_limit.inc CONTENT
"${limit_ms}${limit_restart}
static void connection_limit(uint32_t now_ms)
{${limit_check}}
")
    add_executable(od_silabs_fault_test silabs_fault_test.c ${silabs_transport_sources})
    target_include_directories(od_silabs_fault_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
    foreach(target od_silabs_claim_test od_silabs_recovery_test)
        add_executable(${target} silabs_claim_test.c ${silabs_transport_sources}
            session_fake.c ../../shared/core/od_sec2.c ../../shared/core/od_dispatch.c
            ${OD_BLE_CLAIM_RUNTIME_SOURCES})
        target_include_directories(${target} PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
        target_compile_definitions(${target} PRIVATE OD_CAP_BLE_CLAIM=1 OD_EPD_WITH_ASYNC=1)
    endforeach()
    target_compile_definitions(od_silabs_claim_test PRIVATE OD_CAP_BLE_CLAIM_V2=1)
    target_compile_definitions(od_silabs_recovery_test PRIVATE OD_CAP_BLE_CLAIM_V2=0)
    foreach(target od_silabs_fault_test od_silabs_claim_test od_silabs_recovery_test)
        target_include_directories(${target} PRIVATE
            ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
            ../../targets/efr32bg22-slc)
        target_compile_definitions(${target} PRIVATE
            OD_TEST_REAL_SILABS_PIPE=1
            OD_IDENT_TARGET=OD_IDENT_TARGET_SILABS
            OD_IDENT_BOARD="bg22"
            OPENDISPLAY_BUILD_ID="1a2b3c4d")
        target_link_libraries(${target} od_session_fake_silabs)
    endforeach()
    add_test(NAME silabs_claim COMMAND od_silabs_claim_test)
    add_test(NAME silabs_recovery COMMAND od_silabs_recovery_test)
    foreach(writes cc cr rc)
        add_test(NAME silabs_claim_${writes} COMMAND od_silabs_claim_test ${writes})
        add_test(NAME silabs_recovery_${writes} COMMAND od_silabs_recovery_test ${writes})
    endforeach()
    foreach(writes rr cc cr rc)
        add_test(NAME silabs_lost_finish_${writes} COMMAND od_silabs_claim_test ${writes} lost)
    endforeach()
    add_test(NAME silabs_fault COMMAND od_silabs_fault_test)
endif()

# The shared LED runner. Vendor drivers are gone from this suite entirely: the machine's only
# seam is od_led_app, so the fake is three functions and a millisecond clock the test advances
# itself. An unbounded loop does not fail on its own, hence the timeout.
add_executable(od_led_test led_test.c)
target_link_libraries(od_led_test od_shared)
add_test(NAME led COMMAND od_led_test)
set_tests_properties(led PROPERTIES TIMEOUT 30)

# Shared buzzer policy: the live Firmware/host exponential scale, octave folding, parse and the
# 30-second cap. Hardware PWM remains below od_buzzer_app and is gated per target.
add_executable(od_buzzer_test buzzer_test.c)
target_link_libraries(od_buzzer_test od_shared m)
add_test(NAME buzzer COMMAND od_buzzer_test)
set_tests_properties(buzzer PROPERTIES TIMEOUT 30)

# The BG22 adapter's scheduler, against the production source. led_test covers the machine; this
# covers turning its returned delay into a sleeptimer arm, and re-arming on every expiry -- an
# adapter that stops re-arming leaves a superloop with no watchdog silently stuck.
add_executable(od_silabs_led_adapter_test
    silabs_led_adapter_test.c
    ../../targets/efr32bg22-slc/opendisplay_led.c)
target_include_directories(od_silabs_led_adapter_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_silabs
    ../../targets/efr32bg22-slc)
target_link_libraries(od_silabs_led_adapter_test od_shared_silabs)
add_test(NAME silabs_led_adapter COMMAND od_silabs_led_adapter_test)
set_tests_properties(silabs_led_adapter PROPERTIES TIMEOUT 30)

# bench_dispatch_gate: the two `dispatch-gate` helpers against a fake BLE client.
#
# The tool exists to produce HARDWARE EVIDENCE, and it can drive its stimulus wrongly in two ways
# that look identical in a device log: sealing twice instead of resending retained bytes (which
# tests PIPE duplicate handling, not the replay window), and writing after re-enabling notifications
# instead of before (which withholds nothing). Neither is visible on a board. Both are visible here,
# which is the point of running it before either goes near one.
#
# bleak is stubbed rather than required, so this never degrades to a skip on a machine without the
# BLE stack.
add_test(NAME bench_dispatch_gate
         COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/bench_dispatch_gate_test.py)

# nfc_read_tool: the nfc-read reply decoder. It is the ORACLE for every NFC read hardware row --
# py-opendisplay implements no NFC_SUB_READ -- so a decoder that trusted the declared length would
# pass a device that framed 218 and sent 200, the exact defect those rows exist to catch.
add_test(NAME nfc_read_tool
         COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/nfc_read_tool_test.py)

# vectors_schema: positive AND negative fixtures. A validator is worth its REJECTIONS, and a suite
# that only feeds it the real corpus proves it accepts what already exists -- which it must, or the
# tree would be red. The C12 review found five malformed shapes it accepted; each has a case.
add_test(NAME vectors_schema_fixtures
         COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/vectors_schema_test.py)

# GCC runs the scripts that do not consume a host binary. sticky_panel_candidates and
# the storage downgrade tests drive compiled fixtures, so every compiler must run them.
set_tests_properties(check_fuzz_jobs lut_vectors_fresh refresh_modes_fresh vectors_schema
                     bench_dispatch_gate nfc_read_tool vectors_schema_fixtures
                     build_id_script check_modes ble_claim_invalid_option
                     ble_claim_empty_sysbuild_option ble_claim_empty_global_sysbuild_option
                     PROPERTIES LABELS compiler_independent)

# Nordic config pin bytes are a wire contract and deliberately differ by
# platform: nRF52840 uses absolute port*32+pin values, while nRF54 uses the
# compact packed form. Keep the pure decoder checked without a Zephyr build.
add_executable(od_nordic_pin_codec_test
    nordic_pin_codec_test.c
    ../../targets/nordic-zephyr/src/od_pin_codec.c)

    # nordic_nfc_pins: the NFC antenna reservation in the nRF52840 platform decoder. That file was
    # not compiled by any host test, so the one `if` deciding whether a config may claim P0.09/P0.10
    # had no coverage -- and the failure it prevents is a GPIO write that succeeds and drives
    # nothing. Built at OD_CAP-equivalent NFC-on, which is how every shipping image is built.
    add_executable(od_nordic_nfc_pins_test
        nordic_nfc_pins_test.c
        ../../targets/nordic-zephyr/src/od_pin_codec.c
        ../../targets/nordic-zephyr/src/platform/nrf52840/od_pin_codec_nrf52840.c)
    target_include_directories(od_nordic_nfc_pins_test PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/fake_zephyr
        ../../targets/nordic-zephyr/src)
    target_compile_definitions(od_nordic_nfc_pins_test PRIVATE
        CONFIG_OD_PLATFORM_NRF52840=1
        CONFIG_OD_PLATFORM_NRF54=0
        CONFIG_NFC_T2T_NRFXLIB=1)
    add_test(NAME nordic_nfc_pins COMMAND od_nordic_nfc_pins_test)
target_include_directories(od_nordic_pin_codec_test PRIVATE
    ../../targets/nordic-zephyr/src)
add_test(NAME nordic_pin_codec COMMAND od_nordic_pin_codec_test)

# replay_vectors: the corpus replayed through py-opendisplay's public API. This is the
# dual-stack half of the contract test — the same vectors will later run against the C
# core, and a vector the two sides disagree on is exactly the host/firmware divergence
# this repo exists to eliminate.
#
# Optional by design: it needs Python plus a pinned py-opendisplay from PyPI, which is a
# heavier dependency than a C build should mandate. CI always runs it; a developer with
# neither still gets the compile gate. Absence is reported, never silently skipped —
# a test that vanishes quietly is how coverage rots.
find_package(Python3 COMPONENTS Interpreter)

set(OD_REPLAY_SCRIPT ${CMAKE_CURRENT_LIST_DIR}/replay_vectors.py)
set(OD_VECTORS_DIR   ${CMAKE_CURRENT_LIST_DIR}/../vectors)

if(Python3_FOUND AND EXISTS ${OD_REPLAY_SCRIPT})
    # py-opendisplay must be importable by *this* interpreter. It declares
    # requires-python >=3.13, so a distro python of 3.12 or older cannot host it at all —
    # which is the common local case and must not present as a test failure.
    execute_process(
        COMMAND ${Python3_EXECUTABLE} -c "import opendisplay"
        RESULT_VARIABLE OD_PYOD_IMPORT
        OUTPUT_QUIET ERROR_QUIET)

    if(OD_PYOD_IMPORT EQUAL 0)
        add_test(NAME replay_vectors
                 COMMAND ${Python3_EXECUTABLE} ${OD_REPLAY_SCRIPT} ${OD_VECTORS_DIR})
        set_tests_properties(replay_vectors PROPERTIES LABELS compiler_independent)
        # The runner exits non-zero on failure and prints SKIP lines for vectors it cannot
        # express against the host API; those are not failures. It also exits non-zero on an
        # empty corpus — a runner that is green because it found nothing is the exact
        # failure mode TEST_OWNERSHIP.md indicts in py-opendisplay's own fixture fallbacks.
        message(STATUS "od: replay_vectors test registered (${Python3_EXECUTABLE})")
    else()
        message(WARNING
            "od: py-opendisplay is not importable by ${Python3_EXECUTABLE} "
            "(v${Python3_VERSION}; py-opendisplay 7.14.0 needs >=3.13) — replay_vectors "
            "NOT registered. The corpus is UNCHECKED in this build. CI always runs it; "
            "to run it here: uv run --python 3.13 --with py-opendisplay==7.14.0 "
            "python tests/host/replay_vectors.py tests/vectors")
    endif()
elseif(NOT Python3_FOUND)
    message(WARNING "od: Python3 not found — replay_vectors NOT registered. "
                    "The corpus is unchecked in this build.")
else()
    message(WARNING "od: ${OD_REPLAY_SCRIPT} missing — replay_vectors NOT registered.")
endif()

# Telink TLSR825x (targets/telink-tlsr/). The target's plain-C modules -- the two-bank store,
# the updater state machine, the software CCM/CMAC -- over host stand-ins for the flash and the
# AES and random primitives. The BLE transport uses a stand-in for the SDK.
set(OD_TLSR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../targets/telink-tlsr/src)
add_executable(od_tlsr_ble_test tlsr_ble_test.c od_log_test_stub.c nvs_empty_test_stub.c
    ../../shared/core/od_core.c ${OD_TLSR_SRC}/od_tlsr_ble.c)
target_include_directories(od_tlsr_ble_test PRIVATE ${OD_TLSR_SRC})
target_compile_options(od_tlsr_ble_test PRIVATE -include ${CMAKE_CURRENT_LIST_DIR}/fake_tlsr/ble.h)
target_compile_definitions(od_tlsr_ble_test PRIVATE OD_RXQ_SLOTS=8u OD_PIPE_MAX_W=6u)
target_link_options(od_tlsr_ble_test PRIVATE -Wl,--wrap=od_dispatch_frame)
target_link_libraries(od_tlsr_ble_test od_session_fake_dispatch)
add_test(NAME tlsr_ble COMMAND od_tlsr_ble_test)

# tlsr_clock: the millisecond clock over the turns of the 32-bit timer.
add_executable(od_tlsr_clock_test tlsr_clock_test.c)
target_include_directories(od_tlsr_clock_test PRIVATE ${OD_TLSR_SRC} ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_tlsr_clock_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_tlsr_clock_test PRIVATE -Wl,--gc-sections)
add_test(NAME tlsr_clock COMMAND od_tlsr_clock_test)

add_executable(od_tlsr_config_busy_test tlsr_config_busy_test.c od_log_test_stub.c
    ${OD_TLSR_SRC}/od_tlsr_cmd.c
    ${OD_TLSR_SRC}/od_tlsr_seams.c
    ../../shared/core/od_config_asm.c
    ../../shared/core/od_config.c
    ../../shared/core/od_config_tlv.c
    ../../shared/core/od_config_log.c)
target_include_directories(od_tlsr_config_busy_test PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_TLSR_SRC} ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_tlsr_config_busy_test PRIVATE
    OD_IDENT_TARGET=OD_IDENT_TARGET_TELINK
    OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0 OD_BUILD_ID="host")
target_compile_options(od_tlsr_config_busy_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_tlsr_config_busy_test PRIVATE -Wl,--gc-sections)
add_test(NAME tlsr_config_busy COMMAND od_tlsr_config_busy_test)

add_executable(od_tlsr_claim_panel_test tlsr_claim_panel_test.c od_log_test_stub.c
    ../../shared/core/od_boot_key.c
    ../../shared/core/od_boot_payload.c ../../third_party/qrcode/qrcode.c
    ../../shared/core/od_config_tlv.c
    ../../shared/core/od_boot_screen.c ../../shared/core/od_color.c ../../shared/core/od_config_store.c
    ${OD_TLSR_SRC}/od_tlsr_display.c ${OD_CLAIM_PANEL_SOURCES}
    ../../shared/core/od_display.c ../../shared/core/od_epd_cfg.c
    ../../shared/core/od_epd.c ../../shared/core/od_epd_lut.c ../../shared/core/od_cfg_index.c)
target_include_directories(od_tlsr_claim_panel_test PRIVATE ${OD_SHARED_INCLUDE_DIRS} ${OD_TLSR_SRC})
target_compile_definitions(od_tlsr_claim_panel_test PRIVATE OD_EPD_WITH_ASYNC=1
    OD_CAP_BLE_CLAIM=1 OD_CAP_BLE_CLAIM_V2=1 OD_EPD_WITH_WINDOW=0 OD_EPD_LUT_CACHE=0
    OD_EPD_WITH_PIN_CHECK=OD_CAP_BLE_CLAIM_V2
    OD_CLAIM_TARGET_PANEL=1 OD_CLAIM_SETTLE_MS=2130u OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0)
target_compile_options(od_tlsr_claim_panel_test PRIVATE -ffunction-sections -fdata-sections
    -include ${CMAKE_CURRENT_LIST_DIR}/fake_tlsr/panel_sdk.h)
target_link_options(od_tlsr_claim_panel_test PRIVATE -Wl,--gc-sections)
add_test(NAME tlsr_claim_panel COMMAND od_tlsr_claim_panel_test)
add_test(NAME tlsr_clear_on_boot COMMAND od_tlsr_claim_panel_test clear_on_boot)

add_library(od_fake_tlsr_flash STATIC fake_tlsr/fake_tlsr_flash.c)
target_include_directories(od_fake_tlsr_flash PUBLIC ${CMAKE_CURRENT_LIST_DIR}/fake_tlsr ${OD_TLSR_SRC})
target_link_libraries(od_fake_tlsr_flash PUBLIC od_shared)

# tlsr_store: power cut at every erase/program of a write, an erase and a purge.
add_executable(od_tlsr_store_test tlsr_store_test.c od_log_test_stub.c)
target_link_libraries(od_tlsr_store_test od_fake_tlsr_flash)
add_test(NAME tlsr_store COMMAND od_tlsr_store_test)
# tlsr_store_shipped: the same sweep against the claim build the Telink firmware ships.
add_executable(od_tlsr_store_shipped_test tlsr_store_test.c od_log_test_stub.c
    fake_tlsr/fake_tlsr_flash.c ../../shared/core/od_factory_reset.c
    ../../shared/core/od_sec2.c ../../shared/core/od_sec2_rec.c ../../shared/core/od_config_store.c)
target_compile_options(od_tlsr_store_shipped_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_tlsr_store_shipped_test PRIVATE -Wl,--gc-sections)
target_include_directories(od_tlsr_store_shipped_test PRIVATE fake_tlsr ${OD_TLSR_SRC}
    ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_tlsr_store_shipped_test PRIVATE OD_CAP_BLE_CLAIM=1 OD_CAP_BLE_CLAIM_V2=1
    OD_IDENT_TARGET=OD_IDENT_TARGET_TELINK
    OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0 OD_BUILD_ID="host")
add_test(NAME tlsr_store_shipped COMMAND od_tlsr_store_shipped_test)

foreach(suite tlsr_store_claim tlsr_store_recovery)
    add_executable(od_${suite}_test tlsr_store_claim_test.c od_log_test_stub.c
        ${OD_TLSR_SRC}/od_tlsr_cmd.c ../../shared/core/od_factory_reset.c
        ../../shared/core/od_sec2.c ../../shared/core/od_sec2_rec.c
        ../../shared/core/od_config_store.c ../../shared/core/od_config_asm.c
        ../../shared/core/od_config.c ../../shared/core/od_config_tlv.c
        ../../shared/core/od_config_log.c)
    target_compile_options(od_${suite}_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(od_${suite}_test PRIVATE -Wl,--gc-sections)
    target_include_directories(od_${suite}_test PRIVATE ${OD_TLSR_SRC} ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_${suite}_test PRIVATE OD_CAP_BLE_CLAIM=1 OD_CAP_BLE_CLAIM_V2=$<STREQUAL:${suite},tlsr_store_claim>
        OD_IDENT_TARGET=OD_IDENT_TARGET_TELINK
        OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0 OD_BUILD_ID="host")
    add_test(NAME ${suite} COMMAND od_${suite}_test)
endforeach()

# tlsr_ota: the staged boot flag is set only after the whole image verified.
add_executable(od_tlsr_ota_test tlsr_ota_test.c od_log_test_stub.c nvs_empty_test_stub.c ${OD_TLSR_SRC}/od_tlsr_ota.c)
target_link_libraries(od_tlsr_ota_test od_fake_tlsr_flash)
add_test(NAME tlsr_ota COMMAND od_tlsr_ota_test)

# tlsr_install: the RAM install routine, built for the host; a power cut at every operation and
# page programs that do not take leave a boot flag only on a complete image.
add_executable(od_tlsr_install_test tlsr_install_test.c ${OD_TLSR_SRC}/od_tlsr_install.c)
target_compile_definitions(od_tlsr_install_test PRIVATE OD_TLSR_INSTALL_HOST=1)
target_link_libraries(od_tlsr_install_test od_fake_tlsr_flash)
add_test(NAME tlsr_install COMMAND od_tlsr_install_test)

# tlsr_pins: config pin encoding; port E and PA7 (SWS) are refused (L7).
add_executable(od_tlsr_pins_test tlsr_pins_test.c)
target_include_directories(od_tlsr_pins_test PRIVATE ${OD_TLSR_SRC})
add_test(NAME tlsr_pins COMMAND od_tlsr_pins_test)

# tlsr_reset_state: only a reset inside a boot-screen render stops the boot screen (L1).
add_executable(od_tlsr_reset_state_test tlsr_reset_state_test.c)
target_include_directories(od_tlsr_reset_state_test PRIVATE ${OD_TLSR_SRC})
add_test(NAME tlsr_reset_state COMMAND od_tlsr_reset_state_test)

# tlsr_mac: the flash UID gives the legacy firmware's address; then the MAC record; then a random
# one, made once and kept.
add_executable(od_tlsr_mac_test tlsr_mac_test.c od_log_test_stub.c)
target_link_libraries(od_tlsr_mac_test od_fake_tlsr_flash)
add_test(NAME tlsr_mac COMMAND od_tlsr_mac_test)

# tlsr_crypto: RFC 4493 vectors, a differential against OpenSSL CCM and ECDH; and the shared
# buffer contract the other production HALs are held to.
add_library(od_tlsr_crypto_ref STATIC fake_tlsr/tlsr_crypto_ref.c aes128.c
    ${OD_TLSR_SRC}/od_tlsr_crypto.c ${OD_TLSR_SRC}/od_tlsr_p256.c ${OD_TLSR_SRC}/od_tlsr_spake2.c)
target_include_directories(od_tlsr_crypto_ref PRIVATE ../../third_party/p256-m)
target_include_directories(od_tlsr_crypto_ref PUBLIC ${OD_TLSR_SRC} ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_tlsr_crypto_ref PUBLIC od_shared OpenSSL::Crypto)
add_executable(od_tlsr_crypto_test tlsr_crypto_test.c od_log_test_stub.c nvs_empty_test_stub.c)
target_link_libraries(od_tlsr_crypto_test od_tlsr_crypto_ref)
target_link_options(od_tlsr_crypto_test PRIVATE -Wl,--wrap=od_tlsr_p256_agree -Wl,--wrap=od_tlsr_p256_keygen)
add_test(NAME tlsr_crypto COMMAND od_tlsr_crypto_test)
add_executable(od_crypto_contract_telink crypto_hal_contract_test.c od_log_test_stub.c nvs_empty_test_stub.c)
target_link_libraries(od_crypto_contract_telink od_tlsr_crypto_ref)
add_test(NAME crypto_hal_contract_telink COMMAND od_crypto_contract_telink)

add_executable(od_tlsr_entropy_test tlsr_entropy_test.c ${OD_TLSR_SRC}/od_tlsr_crypto_hw.c
    ${OD_BEARSSL_HASH_SOURCES})
target_compile_definitions(od_tlsr_entropy_test PRIVATE OD_CAP_BLE_CLAIM_V2=1)
target_compile_options(od_tlsr_entropy_test PRIVATE -include ${CMAKE_CURRENT_LIST_DIR}/fake_tlsr/entropy_sdk.h)
target_include_directories(od_tlsr_entropy_test PRIVATE ${OD_TLSR_SRC} ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
target_link_libraries(od_tlsr_entropy_test PRIVATE OpenSSL::Crypto)
add_test(NAME tlsr_entropy COMMAND od_tlsr_entropy_test)

foreach(suite tlsr_spake2 tlsr_spake2_vectors)
    add_executable(od_${suite}_test ${OD_BEARSSL_HASH_SOURCES})
    target_include_directories(od_${suite}_test PRIVATE ${OD_BEARSSL_DIR}/inc ${OD_BEARSSL_DIR}/src)
    target_link_libraries(od_${suite}_test PRIVATE od_tlsr_crypto_ref)
    add_test(NAME ${suite} COMMAND od_${suite}_test)
endforeach()
target_sources(od_tlsr_spake2_test PRIVATE tlsr_spake2_test.c)
target_link_libraries(od_tlsr_spake2_test PRIVATE od_spake2_soft_ref)
target_sources(od_tlsr_spake2_vectors_test PRIVATE spake2_test.c)

# ---- targets/onmicro-om6626: its plain-C modules, over a simulated flash ----
set(OD_OM66_SRC ${CMAKE_CURRENT_LIST_DIR}/../../targets/onmicro-om6626/src)
add_library(od_fake_om66_flash STATIC fake_om66/fake_om66_flash.c)
target_include_directories(od_fake_om66_flash PUBLIC ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC})
target_link_libraries(od_fake_om66_flash PUBLIC od_shared)

# om66_store: power cut at every erase/program of a write, an erase and a purge; the write guard
# keeps the factory regions and the app slot out of reach.
add_executable(od_om66_store_test om66_store_test.c od_log_test_stub.c)
target_link_libraries(od_om66_store_test od_fake_om66_flash)
add_test(NAME om66_store COMMAND od_om66_store_test)

# om66_pins: SWD, BOOT and the ISP UART are never config pins.
add_executable(od_om66_pins_test om66_pins_test.c)
target_include_directories(od_om66_pins_test PRIVATE ${OD_OM66_SRC})
add_test(NAME om66_pins COMMAND od_om66_pins_test)

# om66_wake_pins: the buttons' wake pins follow a config change, over stand-ins for the SDK.
add_executable(od_om66_wake_pins_test om66_wake_pins_test.c od_log_test_stub.c
    ../../shared/core/od_led.c
    ${OD_OM66_SRC}/od_om66_cmd.c
    ${OD_OM66_SRC}/od_om66_button.c
    ${OD_OM66_SRC}/od_om66_led.c
    ${OD_OM66_SRC}/od_om66_sleep.c)
target_include_directories(od_om66_wake_pins_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC} ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_om66_wake_pins_test PRIVATE
    OD_IDENT_TARGET=0x07u
    OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0 OD_BUILD_ID="host")
target_compile_options(od_om66_wake_pins_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_om66_wake_pins_test PRIVATE -Wl,--gc-sections)
add_test(NAME om66_wake_pins COMMAND od_om66_wake_pins_test)

# om66_mac: the factory address from the stock CONF records.
add_executable(od_om66_mac_test om66_mac_test.c)
target_include_directories(od_om66_mac_test PRIVATE ${OD_OM66_SRC})
add_test(NAME om66_mac COMMAND od_om66_mac_test)

# om66_boot_screen: when a boot draws its screen, and what it does instead.
add_executable(od_om66_boot_screen_test om66_boot_screen_test.c od_log_test_stub.c
    ../../shared/core/od_color.c)
target_include_directories(od_om66_boot_screen_test PRIVATE
    fake_om66 ${OD_OM66_SRC} ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_om66_boot_screen_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0
    OD_EPD_WITH_BUSY_LATCH=1)
target_compile_options(od_om66_boot_screen_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_om66_boot_screen_test PRIVATE -Wl,--gc-sections)
add_test(NAME om66_boot_screen COMMAND od_om66_boot_screen_test)

# om66_cpft: the ADC calibration and PMU/radio trims read from the factory CPFT sector.
add_executable(od_om66_cpft_test om66_cpft_test.c)
target_include_directories(od_om66_cpft_test PRIVATE ${OD_OM66_SRC})
add_test(NAME om66_cpft COMMAND od_om66_cpft_test)

# om66_end_ack: an upload's END is acknowledged before the refresh, over stand-ins for the SDK.
add_executable(od_om66_end_ack_test om66_end_ack_test.c od_log_test_stub.c
    ../../shared/core/od_txq.c ../../shared/core/od_cmd.c ../../shared/core/od_advert.c
    ${OD_OM66_SRC}/od_om66_display.c ${OD_OM66_SRC}/od_om66_ble.c)
target_include_directories(od_om66_end_ack_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC} ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_om66_end_ack_test PRIVATE OD_RXQ_SLOTS=8u
    OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0
    OD_EPD_WITH_BUSY_LATCH=1)
target_compile_options(od_om66_end_ack_test PRIVATE -ffunction-sections -fdata-sections
    -include ${CMAKE_CURRENT_LIST_DIR}/fake_om66/panel_sdk.h)
target_link_options(od_om66_end_ack_test PRIVATE -Wl,--gc-sections)
add_test(NAME om66_end_ack COMMAND od_om66_end_ack_test)

# om66_ota_tables: the next update is taken whatever an interrupted one left in the boot tables.
add_executable(od_om66_ota_tables_test om66_ota_tables_test.c)
target_include_directories(od_om66_ota_tables_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME om66_ota_tables COMMAND od_om66_ota_tables_test)

# om66_tone: the buzzer's timer arithmetic and the pins that reach a TIMER0 output.
add_executable(od_om66_tone_test om66_tone_test.c)
target_include_directories(od_om66_tone_test PRIVATE ${OD_OM66_SRC})
add_test(NAME om66_tone COMMAND od_om66_tone_test)

# om66_led: the LED adapter over the shared pattern runner.
add_executable(od_om66_led_test om66_led_test.c ${OD_OM66_SRC}/od_om66_led.c)
target_include_directories(od_om66_led_test PRIVATE ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC})
target_link_libraries(od_om66_led_test od_shared)
add_test(NAME om66_led COMMAND od_om66_led_test)

# om66_sleep: when the idle loop may sleep, over stand-ins for the SDK's power manager.
add_executable(od_om66_sleep_test om66_sleep_test.c ${OD_OM66_SRC}/od_om66_sleep.c)
target_include_directories(od_om66_sleep_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC} ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME om66_sleep COMMAND od_om66_sleep_test)

# om66_crypto: CCM, CMAC and the ECDH key lifecycle over a reference backend (AES from aes128.c,
# P-256 from OpenSSL), and the shared buffer contract.
add_library(od_om66_crypto_ref STATIC fake_om66/om66_crypto_ref.c aes128.c
    ${OD_OM66_SRC}/od_om66_crypto.c)
target_include_directories(od_om66_crypto_ref PUBLIC ${OD_OM66_SRC} ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(od_om66_crypto_ref PUBLIC od_shared OpenSSL::Crypto)
add_executable(od_om66_crypto_test om66_crypto_test.c od_log_test_stub.c nvs_empty_test_stub.c)
target_link_libraries(od_om66_crypto_test od_om66_crypto_ref)
add_test(NAME om66_crypto COMMAND od_om66_crypto_test)
add_executable(od_crypto_contract_om66 crypto_hal_contract_test.c od_log_test_stub.c nvs_empty_test_stub.c)
target_link_libraries(od_crypto_contract_om66 od_om66_crypto_ref)
add_test(NAME crypto_hal_contract_om66 COMMAND od_crypto_contract_om66)

# om66_ble: replies on a live link when a command holds the loop for a refresh, over a stand-in for
# the ROM BLE stack.
add_executable(od_om66_ble_test om66_ble_test.c od_log_test_stub.c ${OD_OM66_SRC}/od_om66_ble.c)
target_include_directories(od_om66_ble_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC})
target_compile_options(od_om66_ble_test PRIVATE
    -include ${CMAKE_CURRENT_LIST_DIR}/fake_om66/omble.h)
target_compile_definitions(od_om66_ble_test PRIVATE OD_RXQ_SLOTS=8u)
target_link_libraries(od_om66_ble_test od_shared)
add_test(NAME om66_ble COMMAND od_om66_ble_test)

add_executable(od_om66_ota_access_test om66_ota_access_test.c ${OD_OM66_SRC}/od_om66_cmd.c)
target_include_directories(od_om66_ota_access_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_om66 ${OD_OM66_SRC} ${OD_OM66_SRC}/ota ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_om66_ota_access_test PRIVATE OD_OM66_OTA=1 OD_IDENT_TARGET=0x07u
    OD_FW_MAJOR=0 OD_FW_MINOR=0 OD_FW_PATCH=0 OD_BUILD_ID="host")
target_compile_options(od_om66_ota_access_test PRIVATE -ffunction-sections -fdata-sections
    -include ${CMAKE_CURRENT_LIST_DIR}/fake_om66/omble.h)
target_link_options(od_om66_ota_access_test PRIVATE -Wl,--gc-sections)
add_test(NAME om66_ota_access COMMAND od_om66_ota_access_test)

include(${CMAKE_CURRENT_LIST_DIR}/drive_coverage.cmake)

# --------------------------------------------------------------------------------------------
# Fuzz targets (tests/fuzz/), Clang only -- -fsanitize=fuzzer is a Clang feature and gcc has no
# libFuzzer. Added here rather than as a separate project so the SAME configure step CI already
# runs builds them, and so they link od_session_fake instead of a second, divergent fake.
if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND EXISTS ${CMAKE_CURRENT_LIST_DIR}/../fuzz/CMakeLists.txt)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../fuzz fuzz)
    message(STATUS "od: Clang detected — tests/fuzz targets registered")
else()
    message(STATUS "od: fuzz targets NOT built (needs Clang); the pre-auth surface is "
                   "UNFUZZED in this build")
endif()

# Telink still defines its profile in the target build.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../../targets/telink-tlsr/CMakeLists.txt"
    telink_sd_exclusion REGEX "^[ ]+OD_STORE_SD_EXCLUDED=1$")
if(NOT telink_sd_exclusion OR NOT "OD_STORE_SD_EXCLUDED=1" IN_LIST OD_PROFILE_SILABS)
    message(FATAL_ERROR "BG22 and Telink must exclude SD sockets")
endif()
set(sd_probe "${CMAKE_CURRENT_BINARY_DIR}/registry_sd_probe.c")
file(WRITE "${sd_probe}" "#include \"od_caps.h\"\nint main(void) { return 0; }\n")
try_compile(sd_allowed "${CMAKE_CURRENT_BINARY_DIR}/registry_sd_excluded" "${sd_probe}"
    CMAKE_FLAGS "-DINCLUDE_DIRECTORIES:STRING=${OD_SHARED_INCLUDE_DIRS}"
    COMPILE_DEFINITIONS -DOD_STORE_SD_EXCLUDED=1 -DOD_STORE_REGISTRY=1 -DOD_STORE_REGISTRY_SD=1
    OUTPUT_VARIABLE sd_output)
if(sd_allowed OR NOT sd_output MATCHES "SD bindings require a registry on a target with SD support")
    message(FATAL_ERROR "SD opt-in was not rejected by the profile guard: ${sd_output}")
endif()

foreach(profile IN ITEMS raw sd silabs)
    set(target od_store_registry_${profile}_test)
    add_executable(${target} store_registry_test.c ${OD_SHARED_SOURCES_APP_STORE_REGISTRY})
    target_include_directories(${target} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${target} PRIVATE OD_STORE_REGISTRY=1)
    add_test(NAME store_registry_${profile} COMMAND ${target})
endforeach()
target_compile_definitions(od_store_registry_sd_test PRIVATE OD_STORE_REGISTRY_SD=1)
target_compile_definitions(od_store_registry_silabs_test PRIVATE ${OD_PROFILE_SILABS})

foreach(profile IN ITEMS raw sd silabs)
    set(target od_store_bindings_${profile}_test)
    add_executable(${target} store_bindings_test.c
        ${OD_SHARED_SOURCES_APP_STORE_REGISTRY}
        ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
        ../../shared/core/od_config_tlv.c)
    target_include_directories(${target} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${target} PRIVATE OD_STORE_REGISTRY=1 OD_STORE_CONFIG_BINDINGS=1)
    add_test(NAME store_bindings_${profile} COMMAND ${target})
endforeach()
target_compile_definitions(od_store_bindings_sd_test PRIVATE OD_STORE_REGISTRY_SD=1)
target_compile_definitions(od_store_bindings_silabs_test PRIVATE ${OD_PROFILE_SILABS})

add_executable(od_store_mark_test store_mark_test.c od_log_test_stub.c nvs_empty_test_stub.c
    ../../shared/core/od_store_mark.c)
target_link_libraries(od_store_mark_test od_shared)
target_compile_definitions(od_store_mark_test PRIVATE OD_STORE_REGISTRY=1 OD_CAP_STORE_INVENTORY=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1)
add_test(NAME store_mark COMMAND od_store_mark_test)

add_executable(od_esp32_smp_test
    ../../targets/esp32-idf/tools/test_flash_nor_esp.cpp
    ../../targets/esp32-idf/hal/od_flash_nor_esp_probe.cpp
    ../../targets/esp32-idf/src/od_partition_esp.cpp
    ../../targets/esp32-idf/src/od_smp.cpp
    ../../targets/esp32-idf/src/od_health_app.cpp
    ../../shared/core/od_health.c)
target_include_directories(od_esp32_smp_test PRIVATE
    ../../targets/esp32-idf/tools/fake_flash_nor_esp ../../targets/esp32-idf/src
    ../../shared/hal ../../shared/core ../../shared/protocol)
target_compile_features(od_esp32_smp_test PRIVATE cxx_std_20)
add_test(NAME esp32_smp COMMAND od_esp32_smp_test)

# Run the production ESP32 adapter and raw slot store against a RAM-backed partition.
function(od_add_esp32_imgstore_test target)
    add_executable(${target} esp32_imgstore_test.cpp fake_esp32/fake_fatfs.cpp
        ../../targets/esp32-idf/src/od_cardstore.cpp
        ../../shared/core/od_slideshow.c
        ../../targets/esp32-idf/src/od_action_app_esp.cpp
        fake_esp32/partition_raw.cpp
        ../../targets/esp32-idf/src/od_flash_nor_esp.cpp
        ../../targets/esp32-idf/src/od_store_esp.cpp
        ${OD_SHARED_SOURCES_APP_IMGSTORE}
        ${OD_SHARED_SOURCES_APP_FLASH}
        ${OD_SHARED_SOURCES_APP_ODF}
        ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
        ../../shared/core/od_cfg_index.c
        nvs_empty_test_stub.c
        od_log_test_stub.c)
    target_include_directories(${target} PRIVATE
        fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal)
    target_compile_definitions(${target} PRIVATE
        OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_STORE_REPORT_BACKEND=1
        OD_IMGSTORE_PRESERVE_UNKNOWN_LAYOUT=1)
    target_link_libraries(${target} od_shared)
endfunction()

od_add_esp32_imgstore_test(od_esp32_imgstore_test)
add_test(NAME esp32_store_profile COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_LIST_DIR}/esp32_store_profile_test.cmake)
add_test(NAME esp32_sdkconfig COMMAND bash ${CMAKE_CURRENT_LIST_DIR}/esp32_sdkconfig_test.sh)
set_tests_properties(esp32_store_profile esp32_sdkconfig PROPERTIES LABELS compiler_independent)
add_test(NAME esp32_imgstore COMMAND od_esp32_imgstore_test)

add_executable(od_esp32_config_busy_test esp32_config_busy_test.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/communication.cpp
    ../../targets/esp32-idf/src/device_control.cpp
    ../../targets/esp32-idf/src/display_service.cpp
    ../../targets/esp32-idf/src/od_cmd_reply.cpp
    ../../targets/esp32-idf/src/od_sd_esp.cpp
    ../../targets/esp32-idf/src/sleep_hold.cpp
    ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
    ../../shared/core/od_config_asm.c
    ../../shared/core/od_config.c
    ../../shared/core/od_color.c
    ../../shared/core/od_txq.c
    od_log_test_stub.c)
target_include_directories(od_esp32_config_busy_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_config_busy_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_CAP_PANEL_CANDIDATES=1
    OD_EPD_WITH_CANDIDATE_ESC=1 OD_EPD_WITH_PIN_CHECK=1
    OD_XFER_SPLIT_HALVES=1 OPENDISPLAY_HAS_WIFI=1)
target_compile_options(od_esp32_config_busy_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_config_busy_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_config_busy COMMAND od_esp32_config_busy_test)
add_test(NAME esp32_sleep_hold_reload COMMAND od_esp32_config_busy_test sleep_hold)
add_test(NAME esp32_bus_battery_pin_range COMMAND od_esp32_config_busy_test pins)

foreach(level DEBUG INFO)
    set(target od_esp32_slide_timing_${level})
    add_executable(${target} esp32_slide_timing_test.cpp ../../targets/esp32-idf/src/od_slide_timing.cpp)
    target_include_directories(${target} PRIVATE ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${target} PRIVATE OD_SLIDE_TIMING=1 OD_LOG_LEVEL=OD_LOG_${level})
    if(level STREQUAL "DEBUG")
        target_sources(${target} PRIVATE ../../shared/core/od_log.c)
    endif()
    add_test(NAME esp32_slide_timing_${level} COMMAND ${target})
endforeach()

add_executable(od_esp32_panel_read_test esp32_panel_read_test.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/buzzer_control.cpp
    ../../targets/esp32-idf/src/od_epd_esp.cpp
    ../../shared/core/od_buzzer.c
    ../../shared/core/od_log.c)
target_include_directories(od_esp32_panel_read_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_panel_read_test PRIVATE
    OD_CAP_PANEL_CANDIDATES=1 OD_EPD_WITH_PIN_CHECK=1 OD_EPD_WITH_CANDIDATE_ESC=1)
add_test(NAME esp32_panel_read COMMAND od_esp32_panel_read_test)
add_test(NAME esp32_panel_close COMMAND od_esp32_panel_read_test close)
add_test(NAME esp32_panel_fault COMMAND od_esp32_panel_read_test fault)
add_test(NAME esp32_panel_melody COMMAND od_esp32_panel_read_test melody)

function(od_esp32_panel_test target candidates)
    add_executable(${target} esp32_panel_candidates_test.cpp
        ../../targets/esp32-idf/src/od_display_esp.cpp
        ../../shared/core/od_color.c
        ../../shared/core/od_display.c
        ../../shared/core/od_drive_rect.c
        ../../shared/core/od_config_store.c
        ../../shared/core/od_config_tlv.c
        ../../shared/core/od_cfg_index.c
        ../../shared/core/od_epd_cfg.c
        ../../shared/core/od_epd.c
        ../../shared/core/od_epd_lut.c
        od_log_test_stub.c)
    target_include_directories(${target} PRIVATE
        fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${target} PRIVATE
        OD_CAP_PANEL_CANDIDATES=${candidates} OD_EPD_WITH_PIN_CHECK=1 OD_EPD_WITH_CANDIDATE_ESC=1
        OD_IDENT_TARGET=OD_IDENT_TARGET_ESP32)
    if(candidates)
        target_sources(${target} PRIVATE ../../shared/core/od_action.c ../../shared/core/od_slideshow.c)
        target_compile_definitions(${target} PRIVATE OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_CAP_SPI_RAW=1)
    endif()
    target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${target} PRIVATE -Wl,--gc-sections)
endfunction()
foreach(candidates 0 1)
    set(target od_esp32_panel_candidates_${candidates}_test)
    od_esp32_panel_test(${target} ${candidates})
    add_test(NAME esp32_panel_candidates_${candidates} COMMAND ${target})
endforeach()
od_esp32_panel_test(od_esp32_raw_fault_test 1)
target_sources(od_esp32_raw_fault_test PRIVATE
    fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/hal/od_hal_gpio.c
    ../../targets/esp32-idf/src/od_epd_esp.cpp)
target_compile_definitions(od_esp32_raw_fault_test PRIVATE OD_TEST_REAL_PANEL=1)
add_test(NAME esp32_raw_fault COMMAND od_esp32_raw_fault_test raw-fault)
add_test(NAME esp32_panel_fault_power COMMAND od_esp32_panel_candidates_1_test fault-power)
add_test(NAME esp32_raw_busy_during_upload COMMAND od_esp32_panel_candidates_1_test upload-busy)
add_test(NAME esp32_raw_close_for_unswitched_sd COMMAND od_esp32_panel_candidates_1_test upload-sd)
add_test(NAME esp32_boot_after_config_write COMMAND od_esp32_panel_candidates_1_test boot-request)
add_test(NAME esp32_raw_slideshow_identity COMMAND od_esp32_panel_candidates_1_test raw-identity)
add_test(NAME esp32_raw_slideshow_busy COMMAND od_esp32_panel_candidates_1_test raw-slideshow-busy)
add_test(NAME esp32_raw_slideshow_open_failure COMMAND od_esp32_panel_candidates_1_test raw-open-failure)
add_test(NAME esp32_raw_action_timer COMMAND od_esp32_panel_candidates_1_test raw-action-timer)
add_test(NAME esp32_wake_config_write COMMAND od_esp32_panel_candidates_1_test wake-config-write)

foreach(sd_test_target IN ITEMS od_esp32_sd_test od_esp32_sd_octal_test od_esp32_sd_guard_test
                               od_esp32_sd_coexistence_test)
    add_executable(${sd_test_target} esp32_sd_test.cpp fake_esp32/fake_esp32.c
        ../../targets/esp32-idf/src/config_parser.cpp
        ../../targets/esp32-idf/src/display_native.cpp
        ../../targets/esp32-idf/src/display_service.cpp
        ../../targets/esp32-idf/src/od_display_esp.cpp
        ../../targets/esp32-idf/src/od_sd_esp.cpp
        ../../shared/core/od_config.c
        ../../shared/core/od_config_log.c
        ../../shared/core/od_config_tlv.c
        ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
        od_log_test_stub.c)
    target_include_directories(${sd_test_target} PRIVATE
        fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(${sd_test_target} PRIVATE
        OD_SD_SELF_CHECK=1 OD_IDENT_TARGET=OD_IDENT_TARGET_FIRMWARE
        OD_DRIVE_NATIVE=1 OD_XFER_SPLIT_HALVES=1)
    target_compile_options(${sd_test_target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${sd_test_target} PRIVATE -Wl,--gc-sections -Wl,--wrap=spi_bus_free)
endforeach()
target_sources(od_esp32_sd_test PRIVATE ../../targets/esp32-idf/src/od_slide_timing.cpp)
# Keep config_parser's debug-only network diagnostics out of the SD fixture.
set_property(SOURCE esp32_sd_test.cpp ../../targets/esp32-idf/src/od_sd_esp.cpp
    ../../targets/esp32-idf/src/od_slide_timing.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,od_esp32_sd_test>:OD_SLIDE_TIMING=1;OD_LOG_LEVEL=OD_LOG_DEBUG>")
target_link_options(od_esp32_sd_test PRIVATE -Wl,--wrap=_od_log)
target_compile_definitions(od_esp32_sd_octal_test PRIVATE CONFIG_SPIRAM_MODE_OCT=1)
target_compile_definitions(od_esp32_sd_guard_test PRIVATE OD_SD_TRANSACTION_GUARD=1)
target_compile_definitions(od_esp32_sd_coexistence_test PRIVATE
    OD_ESP32_STORE_COEXISTENCE=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1)
add_test(NAME esp32_sd_detect_coexistence COMMAND od_esp32_sd_coexistence_test detect)
add_test(NAME esp32_sd_records COMMAND od_esp32_sd_test records)
add_test(NAME esp32_sd_records_octal COMMAND od_esp32_sd_octal_test records)
add_test(NAME esp32_sd_mount COMMAND od_esp32_sd_test mount)
add_test(NAME esp32_sd_detect COMMAND od_esp32_sd_test detect)
add_test(NAME esp32_sd_panel COMMAND od_esp32_sd_test panel)
add_test(NAME esp32_sd_shutdown COMMAND od_esp32_sd_test shutdown)
add_test(NAME esp32_sd_sleep COMMAND od_esp32_sd_test sleep)
add_test(NAME esp32_sd_bounds COMMAND od_esp32_sd_test bounds)
add_test(NAME esp32_sd_loss COMMAND od_esp32_sd_test loss)
add_test(NAME esp32_sd_read_retry COMMAND od_esp32_sd_test read_retry)
add_test(NAME esp32_sd_policy_reload COMMAND od_esp32_sd_test policy_reload)
add_test(NAME esp32_config_clear_warm_panel COMMAND od_esp32_sd_test config_clear)
add_test(NAME esp32_wifi_password COMMAND od_esp32_sd_test wifi_password)
add_test(NAME esp32_sd_guard_replacement COMMAND od_esp32_sd_guard_test guard_replacement)
add_test(NAME esp32_sd_guard_edge COMMAND od_esp32_sd_guard_test guard_edge)
add_test(NAME esp32_sd_guard_mark_errors COMMAND od_esp32_sd_guard_test guard_mark_errors)
add_test(NAME esp32_sd_guard_disk_errors COMMAND od_esp32_sd_guard_test guard_disk_errors)
add_test(NAME esp32_sd_guard_lifecycle COMMAND od_esp32_sd_guard_test guard_lifecycle)
add_test(NAME esp32_sd_guard_lease COMMAND od_esp32_sd_guard_test guard_lease)
add_test(NAME esp32_sd_guard_reload COMMAND od_esp32_sd_guard_test guard_reload)

function(od_add_cardstore_test target)
    set(shared_library od_shared)
    if(ARGC GREATER 1)
        set(shared_library ${ARGV1})
    endif()
    add_executable(${target} esp32_cardstore_test.cpp fake_esp32/fake_fatfs.cpp
        ../../targets/esp32-idf/src/od_inflate_app.cpp
        ../../targets/esp32-idf/src/od_cardstore.cpp
        ../../targets/esp32-idf/src/od_store_esp.cpp
        fake_esp32/partition_raw.cpp
        ../../targets/esp32-idf/src/od_flash_nor_esp.cpp
        ../../targets/esp32-idf/src/display_service.cpp
        ../../targets/esp32-idf/src/communication.cpp
        ../../targets/esp32-idf/src/od_cmd_reply.cpp
        ../../targets/esp32-idf/src/session_guard.cpp
        ../../targets/esp32-idf/src/link_owner.cpp
        ../../targets/esp32-idf/src/wake_action.cpp
        ${OD_SHARED_SOURCES_APP_FLASH}
        ${OD_SHARED_SOURCES_APP_IMGSTORE}
        ${OD_SHARED_SOURCES_APP_ODF}
        ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
        ${OD_SHARED_SOURCES_APP_XFER}
        ../../shared/core/od_slideshow.c
        ../../shared/core/od_cfg_index.c
        ../../shared/core/od_txq.c
        nvs_empty_test_stub.c)
    target_include_directories(${target} PRIVATE
        fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal)
    target_compile_definitions(${target} PRIVATE
        OD_CAP_DRIVE_WRITE=1 OD_DRIVE_NATIVE=1
        OD_CAP_ACTION=1 OD_CAP_WAKE_ACTION=1 OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_STORE_REPORT_BACKEND=1
        OD_XFER_DIRECT_AUTO_END=0 OD_XFER_SPLIT_HALVES=1 OPENDISPLAY_HAS_WIFI=1 OPENDISPLAY_FASTEPD=1
        OPENDISPLAY_USE_TINFL=0)
    target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${target} PRIVATE -Wl,--gc-sections)
    target_link_libraries(${target} PRIVATE ${shared_library})
endfunction()

od_add_esp32_imgstore_test(od_esp32_imgstore_registry_test)
od_add_cardstore_test(od_esp32_cardstore_registry_test)
foreach(target IN ITEMS od_esp32_imgstore_registry_test od_esp32_cardstore_registry_test)
    target_sources(${target} PRIVATE ${OD_SHARED_SOURCES_APP_STORE_REGISTRY})
    target_compile_definitions(${target} PRIVATE OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1)
endforeach()
add_test(NAME esp32_imgstore_registry COMMAND od_esp32_imgstore_registry_test)
foreach(card_test IN ITEMS list cache deferred_boot reset nor_upload_warm conflict_reload
                           legacy_erase_scope)
    add_test(NAME esp32_cardstore_registry_${card_test} COMMAND od_esp32_cardstore_registry_test ${card_test})
endforeach()

od_add_esp32_imgstore_test(od_esp32_imgstore_coexistence_test)
od_add_cardstore_test(od_esp32_cardstore_coexistence_test)
foreach(target IN ITEMS od_esp32_imgstore_coexistence_test od_esp32_cardstore_coexistence_test)
    target_sources(${target} PRIVATE ${OD_SHARED_SOURCES_APP_STORE_REGISTRY})
    target_compile_definitions(${target} PRIVATE
        OD_ESP32_STORE_COEXISTENCE=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1)
endforeach()
target_link_options(od_esp32_imgstore_coexistence_test PRIVATE -Wl,--wrap=od_imgstore_mount_existing)
target_compile_definitions(od_esp32_cardstore_coexistence_test PRIVATE OD_SD_TRANSACTION_GUARD=1)
add_test(NAME esp32_imgstore_coexistence COMMAND od_esp32_imgstore_coexistence_test coexistence)
add_test(NAME esp32_cardstore_coexistence COMMAND od_esp32_cardstore_coexistence_test coexistence)

add_executable(od_esp32_store_qualified_test esp32_store_qualified_test.cpp fake_esp32/fake_fatfs.cpp
    ../../shared/core/od_cmd_flash.c
    ../../targets/esp32-idf/src/od_store_qualified_esp.cpp
    ../../targets/esp32-idf/src/od_cardstore.cpp
    ../../targets/esp32-idf/src/od_store_esp.cpp
    ../../targets/esp32-idf/src/od_partition_esp.cpp
    ../../targets/esp32-idf/hal/od_flash_nor_esp_probe.cpp
    ../../shared/core/od_cmd_store.c
    ../../targets/esp32-idf/src/od_flash_nor_esp.cpp
    ../../targets/esp32-idf/src/od_action_app_esp.cpp
    ../../shared/core/od_slideshow.c
    ../../shared/core/od_store_reset.c
    ../../shared/core/od_store_adopt.c
    ../../shared/core/od_store_erase.c
    ../../shared/core/od_store_registry.c
    ${OD_SHARED_SOURCES_APP_IMGSTORE}
    ${OD_SHARED_SOURCES_APP_ODF}
    ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
    ../../shared/core/od_cfg_index.c
    nvs_empty_test_stub.c
    od_log_test_stub.c)
target_include_directories(od_esp32_store_qualified_test PRIVATE
    ../../targets/esp32-idf/tools/fake_flash_nor_esp fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal)
target_compile_definitions(od_esp32_store_qualified_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_STORE_REPORT_BACKEND=1
    OD_ESP32_STORE_COEXISTENCE=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1
    OD_SD_TRANSACTION_GUARD=1 OD_CAP_STORE_INVENTORY=1 OD_IMGSTORE_PRESERVE_UNKNOWN_LAYOUT=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_INITIALIZE=1 OD_IMGSTORE_DECODE=1 OD_STORE_INITIALIZE_GUARD=1
    OD_CAP_STORE_WRITE=1 OD_CAP_STORE_ERASE=1 OD_CAP_STORE_DISPLAY=1 OPENDISPLAY_ENABLE_WIFI=1)
target_link_options(od_esp32_store_qualified_test PRIVATE -Wl,--wrap=od_store_initialize_authorized)
target_link_libraries(od_esp32_store_qualified_test od_shared)
foreach(qualified_test IN ITEMS inventory scoped card_files card_swap replace_guards card_mark raw_mark
                               legacy_mark legacy_selection factory_reset publish_waits handoff_identity panel_owns_bus
                               reformat raw_states raw_initialize raw_scrub raw_wire raw_wire_unclaimed raw_wire_lan raw_wire_lan_tls raw_refusal raw_cuts handoff_removal raw_erase_busy socket_config panel_warm)
    add_test(NAME esp32_store_qualified_${qualified_test}
             COMMAND od_esp32_store_qualified_test ${qualified_test})
endforeach()

# The display worker and transfer guards with qualified stores. The store capabilities change
# shared struct layouts, so the shared archive is compiled with them too.
add_library(od_shared_esp_qualified STATIC ${OD_SHARED_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c)
target_include_directories(od_shared_esp_qualified PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_shared_esp_qualified PUBLIC OD_STORE_JOIN_DRAW=1
    OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1 OD_CAP_STORE_INVENTORY=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_WRITE=1 OD_CAP_STORE_ERASE=1
    OD_CAP_STORE_DISPLAY=1)
od_add_cardstore_test(od_esp32_cardstore_qualified_test od_shared_esp_qualified)
target_sources(od_esp32_cardstore_qualified_test PRIVATE ${OD_SHARED_SOURCES_APP_STORE_REGISTRY}
    ../../targets/esp32-idf/src/od_store_qualified_esp.cpp
    ../../shared/core/od_store_reset.c)
target_compile_definitions(od_esp32_cardstore_qualified_test PRIVATE
    OD_ESP32_STORE_COEXISTENCE=1 OD_SD_TRANSACTION_GUARD=1)
target_link_options(od_esp32_cardstore_qualified_test PRIVATE -Wl,--wrap=od_store_write_active
    -Wl,--wrap=od_store_write_invalidate -Wl,--wrap=od_xfer_replace_active)
foreach(card_test IN ITEMS qualified_display qualified_display_swap qualified_draw_removal qualified_draw_latch qualified_upload_lost
                           qualified_open_failure qualified_xfer_clear qualified_legacy_owner)
    add_test(NAME esp32_cardstore_${card_test} COMMAND od_esp32_cardstore_qualified_test ${card_test})
endforeach()

add_executable(od_esp32_nvs_store_test esp32_nvs_store_test.c od_log_test_stub.c
    ../../targets/esp32-idf/hal/od_hal_nvs.c
    ../../targets/esp32-idf/hal/od_hal_nvs_store.c)
target_include_directories(od_esp32_nvs_store_test PRIVATE fake_esp32 ../../targets/esp32-idf/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_nvs_store_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_ACTION=1 OD_CAP_SLIDESHOW=1 OD_CAP_STORE_INVENTORY=1
    OD_CAP_STORE_DISPLAY=1 OD_STORE_REGISTRY=1 OD_STORE_SLIDESHOW=1
    OD_STORE_ORDERED_NAV=1)
add_test(NAME esp32_nvs_store COMMAND od_esp32_nvs_store_test)

# Ordered navigation across the partition and the card, as the coexistence build plays it.
add_library(od_shared_esp_ordered STATIC ${OD_SHARED_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c)
target_include_directories(od_shared_esp_ordered PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_shared_esp_ordered PUBLIC OD_STORE_JOIN_DRAW=1 OD_STORE_SHUFFLE_LIST=1
    OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1 OD_CAP_STORE_INVENTORY=1
    OD_STORE_FACTORY_RESET=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_WRITE=1 OD_CAP_STORE_ERASE=1
    OD_CAP_STORE_DISPLAY=1 OD_STORE_SLIDESHOW=1 OD_STORE_ORDERED_NAV=1 OD_STORE_SLIDESHOW_CAPACITY=2
    OD_CAP_ACTION=1 OD_CAP_WAKE_ACTION=1 OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_STORE_REPORT_BACKEND=1)
od_add_cardstore_test(od_esp32_cardstore_ordered_test od_shared_esp_ordered)
target_sources(od_esp32_cardstore_ordered_test PRIVATE ${OD_SHARED_SOURCES_APP_STORE_REGISTRY}
    ../../targets/esp32-idf/src/od_store_qualified_esp.cpp
    ../../shared/core/od_store_reset.c)
target_compile_definitions(od_esp32_cardstore_ordered_test PRIVATE
    OD_ESP32_STORE_COEXISTENCE=1 OD_SD_TRANSACTION_GUARD=1)
target_link_options(od_esp32_cardstore_ordered_test PRIVATE -Wl,--wrap=od_store_write_active
    -Wl,--wrap=od_store_write_invalidate -Wl,--wrap=od_xfer_replace_active)
foreach(card_test IN ITEMS ordered_mixed ordered_shuffle ordered_pick ordered_glass ordered_bad_run ordered_list_failure
                           ordered_removal ordered_card_error ordered_swap ordered_draw_open ordered_mounts ordered_recheck ordered_files
                           ordered_wake_cancel ordered_redraw_failure ordered_sleep ordered_persist
                           ordered_legacy ordered_unreadable_picture ordered_low_memory
                           qualified_display qualified_display_swap qualified_draw_removal
                           qualified_draw_latch qualified_upload_lost qualified_xfer_clear
                           list upload upload_magic erase_magic display wake_admission cache remount
                           sleep_identity reset deferred_boot conflict_reload guard_transfer_loss
                           guard_erase_loss guard_abort guard_magic_loss)
    add_test(NAME esp32_cardstore_${card_test}_ordered COMMAND od_esp32_cardstore_ordered_test ${card_test})
endforeach()

od_add_cardstore_test(od_esp32_cardstore_owner_test)
target_sources(od_esp32_cardstore_owner_test PRIVATE ../../targets/esp32-idf/src/od_store_qualified_esp.cpp)
target_compile_definitions(od_esp32_cardstore_owner_test PRIVATE OD_STORE_LEGACY_OWNER=1 OD_SD_TRANSACTION_GUARD=1)
foreach(medium IN ITEMS raw sd)
    add_test(NAME esp32_production_owner_${medium} COMMAND od_esp32_cardstore_owner_test ${medium})
endforeach()

od_add_cardstore_test(od_esp32_cardstore_test)
target_compile_definitions(od_esp32_cardstore_test PRIVATE OD_CAP_BLE_CLAIM=1)
add_test(NAME esp32_claim_revoke COMMAND od_esp32_cardstore_test claim_revoke)
od_add_cardstore_test(od_esp32_cardstore_guard_test)
target_compile_definitions(od_esp32_cardstore_guard_test PRIVATE OD_SD_TRANSACTION_GUARD=1)
foreach(card_test IN ITEMS guard_transfer_loss guard_erase_loss guard_abort guard_magic_loss)
    add_test(NAME esp32_cardstore_${card_test} COMMAND od_esp32_cardstore_guard_test ${card_test})
endforeach()

foreach(card_test IN ITEMS list upload upload_magic erase_magic display cache remount shutdown_failure
                           sleep_identity sleep_identity_dropped
                           reset interrupted deferred_boot read_only display_heap slideshow_heap
                           cache_payload_error cache_listed_slot cache_many_read_errors)
    add_test(NAME esp32_cardstore_${card_test} COMMAND od_esp32_cardstore_test ${card_test})
endforeach()

add_test(NAME esp32_drive_end_runtime COMMAND od_esp32_cardstore_test drive_end_runtime)
add_test(NAME esp32_nor_slot_read_failure COMMAND od_esp32_cardstore_test nor_read_failure)
add_test(NAME esp32_nor_slot_revalidate COMMAND od_esp32_cardstore_test nor_slot_revalidate)
add_test(NAME esp32_nor_slot_pieces COMMAND od_esp32_cardstore_test nor_slot_pieces)
add_test(NAME esp32_nor_slot_panel_failure COMMAND od_esp32_cardstore_test nor_slot_panel_failure)
add_test(NAME esp32_nor_slot_native_panel_failure COMMAND od_esp32_cardstore_test nor_slot_native_panel_failure)
add_test(NAME esp32_nor_upload_warm COMMAND od_esp32_cardstore_test nor_upload_warm)
add_test(NAME esp32_slot_wake_admission COMMAND od_esp32_cardstore_test wake_admission)

add_executable(od_esp32_sleep_hold_test esp32_sleep_hold_test.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/sleep_hold.cpp od_log_test_stub.c)
target_include_directories(od_esp32_sleep_hold_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_sleep_hold_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_sleep_hold_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_sleep_hold COMMAND od_esp32_sleep_hold_test)

# esp32_wifi: wifi_service.cpp is included by the test, which declares the ESP-IDF, lwIP and mbedTLS
# names it uses. Their headers are empty here.
set(OD_ESP32_WIFI_FAKE ${CMAKE_CURRENT_BINARY_DIR}/fake_esp32_wifi)
foreach(header IN ITEMS mdns esp_wifi esp_netif esp_event lwip/sockets mbedtls/ssl mbedtls/ctr_drbg
        mbedtls/entropy mbedtls/net_sockets mbedtls/ssl_ciphersuites mbedtls/platform esp_rtc_time)
    file(WRITE ${OD_ESP32_WIFI_FAKE}/${header}.h "")
endforeach()
add_executable(od_esp32_wifi_test esp32_wifi_test.cpp ../../shared/core/od_cmd.c od_log_test_stub.c
    ../../targets/esp32-idf/hal/od_hal_radio.cpp ../../targets/esp32-idf/src/session_guard.cpp)
target_include_directories(od_esp32_wifi_test PRIVATE ${OD_ESP32_WIFI_FAKE}
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ../../targets/esp32-idf/ble
    ${OD_SHARED_INCLUDE_DIRS})
# What the board files set. A file that does not read wifi_service.h must fail here as in the firmware.
target_compile_definitions(od_esp32_wifi_test PRIVATE OPENDISPLAY_ENABLE_WIFI)
add_test(NAME esp32_wifi COMMAND od_esp32_wifi_test)

add_executable(od_esp32_claim_indicators_test esp32_claim_indicators_test.cpp
    ../../targets/esp32-idf/src/main.cpp ../../targets/esp32-idf/src/device_control.cpp
    ../../targets/esp32-idf/src/buzzer_control.cpp ../../targets/esp32-idf/src/boot_screen.cpp
    ../../shared/core/od_ble_claim_service.c ${OD_BLE_CLAIM_SOURCE}
    ../../shared/core/od_txq.c ../../shared/core/od_reply.c
    ../../shared/core/od_led.c ../../shared/core/od_buzzer.c od_log_test_stub.c)
target_include_directories(od_esp32_claim_indicators_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ../../targets/esp32-idf/ble
    ${OD_SHARED_INCLUDE_DIRS} ${OD_BEARSSL_DIR}/inc)
target_compile_definitions(od_esp32_claim_indicators_test PRIVATE DISABLE_USB_SERIAL
    OD_CAP_BLE_CLAIM=1 OD_CAP_BLE_CLAIM_V2=1 OD_CAP_ACTION=1 OD_EPD_WITH_ASYNC=1 OD_DISPLAY_SHARED_BOOT_SINK=0
    OD_PURGE_REWRITES_STORAGE=1)
target_compile_options(od_esp32_claim_indicators_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_claim_indicators_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_claim_indicators COMMAND od_esp32_claim_indicators_test)

add_executable(od_esp32_claim_sleep_test esp32_claim_sleep_test.cpp
    ../../targets/esp32-idf/src/device_control.cpp
    ../../shared/core/od_deep_sleep.c ../../shared/core/od_config_tlv.c od_log_test_stub.c)
target_include_directories(od_esp32_claim_sleep_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_claim_sleep_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_claim_sleep_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_claim_sleep COMMAND od_esp32_claim_sleep_test)

foreach(pin_test_target IN ITEMS od_esp32_pin_range_test od_esp32_pin_range_octal_test
                                 od_esp32_pin_range_c3_test)
    add_executable(${pin_test_target} esp32_pin_range_test.cpp fake_esp32/fake_esp32.c
        ../../targets/esp32-idf/hal/od_hal_adc.c
        ../../targets/esp32-idf/hal/od_hal_gpio.c
        ../../targets/esp32-idf/src/buzzer_hw.cpp
        ../../targets/esp32-idf/src/device_control.cpp
        ../../targets/esp32-idf/src/od_touch_app.cpp
        ../../targets/esp32-idf/src/power_latch.cpp
        ../../targets/esp32-idf/src/wake_button.cpp)
    target_include_directories(${pin_test_target} PRIVATE
        fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
    target_compile_options(${pin_test_target} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${pin_test_target} PRIVATE -Wl,--gc-sections)
endforeach()
target_compile_definitions(od_esp32_pin_range_octal_test PRIVATE
    CONFIG_SPIRAM=1 CONFIG_SPIRAM_MODE_OCT=1)
target_compile_definitions(od_esp32_pin_range_c3_test PRIVATE CONFIG_IDF_TARGET_ESP32C3=1)
add_test(NAME esp32_pin_range COMMAND od_esp32_pin_range_test)
add_test(NAME esp32_pin_range_octal COMMAND od_esp32_pin_range_octal_test)
add_test(NAME esp32_pin_range_c3 COMMAND od_esp32_pin_range_c3_test)

add_executable(od_esp32_wake_pulls_test esp32_wake_pulls_test.cpp
    ../../targets/esp32-idf/src/wake_button.cpp od_log_test_stub.c)
target_include_directories(od_esp32_wake_pulls_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_wake_pulls_test PRIVATE
    SOC_PM_SUPPORT_EXT0_WAKEUP=1 SOC_PM_SUPPORT_EXT1_WAKEUP=1)
add_test(NAME esp32_wake_pulls COMMAND od_esp32_wake_pulls_test)

add_executable(od_esp32_touch_power_test esp32_touch_power_test.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/od_touch_app.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_touch_power_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_touch_power_test PRIVATE
    CONFIG_IDF_TARGET_ESP32S3=1 CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1)
target_link_libraries(od_esp32_touch_power_test od_shared)
add_test(NAME esp32_touch_power COMMAND od_esp32_touch_power_test)

add_executable(od_esp32_usb_power_test esp32_usb_power_test.cpp
    ../../targets/esp32-idf/src/usb_power.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_usb_power_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_usb_power_test PRIVATE
    CONFIG_IDF_TARGET_ESP32S3=1 CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1)
add_test(NAME esp32_usb_power COMMAND od_esp32_usb_power_test)

# Behind a USB-UART chip, and with the console on the chip's own USB port.
foreach(port IN ITEMS uart usb_console)
    add_executable(od_esp32_light_sleep_${port}_test esp32_light_sleep_test.cpp
        ../../targets/esp32-idf/src/light_sleep.cpp)
    target_include_directories(od_esp32_light_sleep_${port}_test PRIVATE fake_esp fake_esp32
        ../../targets/esp32-idf/ble ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
    target_compile_definitions(od_esp32_light_sleep_${port}_test PRIVATE CONFIG_IDF_TARGET_ESP32S3=1
        CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1 CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240)
    add_test(NAME esp32_light_sleep_${port} COMMAND od_esp32_light_sleep_${port}_test)
endforeach()
target_compile_definitions(od_esp32_light_sleep_usb_console_test PRIVATE CONFIG_ESP_CONSOLE_USB_CDC=1)

add_executable(od_esp32_button_events_test esp32_button_events_test.cpp
    ../../targets/esp32-idf/src/device_control.cpp od_log_test_stub.c)
target_include_directories(od_esp32_button_events_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_button_events_test PRIVATE CONFIG_IDF_TARGET_ESP32S3=1
    CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1)
target_compile_options(od_esp32_button_events_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_button_events_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_button_events COMMAND od_esp32_button_events_test)

# ESP32 wake policy with the action runner, slideshow and the ESP32 adapters.
add_executable(od_esp32_wake_action_test esp32_wake_action_test.cpp
    fake_esp32/retained_slideshow.c
    ../../shared/core/od_action.c
    ../../shared/core/od_batt_low.c
    ../../shared/core/od_cmd_flash.c
    ../../shared/core/od_led.c
    ../../targets/esp32-idf/src/device_control.cpp
    ../../targets/esp32-idf/src/link_owner.cpp
    ../../targets/esp32-idf/src/low_battery.cpp
    ../../targets/esp32-idf/src/od_action_app_esp.cpp
    ../../targets/esp32-idf/src/od_touch_app.cpp
    ../../targets/esp32-idf/src/rtc_pcf8563.cpp
    ../../targets/esp32-idf/src/wake_action.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_wake_action_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_wake_action_test PRIVATE
    OD_CAP_ACTION=1 OD_CAP_WAKE_ACTION=1 OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1
    OD_SLIDESHOW_STORAGE= OD_ESP32_LOW_BATTERY=1)
target_compile_options(od_esp32_wake_action_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_wake_action_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_wake_action COMMAND od_esp32_wake_action_test)
add_test(NAME esp32_wake_sleep_wins COMMAND od_esp32_wake_action_test sleep)
add_test(NAME esp32_wake_admission_wins COMMAND od_esp32_wake_action_test admission)
add_test(NAME esp32_wake_late_admission COMMAND od_esp32_wake_action_test late_admission)

# Run production setup() and loop() with a deterministic clock and device fakes.
add_executable(od_esp32_main_loop_test esp32_main_loop_test.cpp
    ../../shared/core/od_action.c
    ../../shared/core/od_batt_low.c
    ../../shared/core/od_cmd.c
    ../../shared/core/od_rxq.c
    ../../shared/core/od_txq.c
    ../../targets/esp32-idf/src/link_owner.cpp
    ../../targets/esp32-idf/src/low_battery.cpp
    ../../shared/core/od_wake_info.c
    ../../targets/esp32-idf/src/main.cpp
    ../../targets/esp32-idf/src/wake_action.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_main_loop_test PRIVATE
    fake_esp32 ../../targets/esp32-idf/src ../../targets/esp32-idf/hal
    ../../targets/esp32-idf/ble ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_main_loop_test PRIVATE
    OD_ESP32_STORE_COEXISTENCE=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1 OD_CAP_STORE_INVENTORY=1
    OD_CAP_STORE_DISPLAY=1 OD_STORE_SLIDESHOW=1 OD_CAP_SLIDESHOW=1 OD_STORE_ORDERED_NAV=1
    DISABLE_USB_SERIAL OD_CAP_ACTION=1 OD_CAP_WAKE_ACTION=1 OD_CAP_IMGSTORE=1 OD_ESP32_LOW_BATTERY=1
    OD_PURGE_REWRITES_STORAGE=1 OPENDISPLAY_ENABLE_WIFI)
set_property(SOURCE ../../targets/esp32-idf/src/main.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "$<$<IN_LIST:$<TARGET_PROPERTY:NAME>,od_esp32_main_loop_test;od_esp32_light_sleep_loop_test>:OD_SLIDE_TIMING=1;OD_LOG_LEVEL=OD_LOG_DEBUG>")
set_property(SOURCE ../../targets/esp32-idf/src/main.cpp APPEND PROPERTY COMPILE_OPTIONS
    -Wno-missing-braces -Wno-missing-field-initializers -Wno-unused-parameter)
target_compile_options(od_esp32_main_loop_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(od_esp32_main_loop_test PRIVATE -Wl,--gc-sections)
foreach(loop_test IN ITEMS refresh press_in_refresh low_battery claim_deadline claim_idle release_restart host_at_expiry host_in_refresh sd_sleep low_battery_sd_fault sleep_switched_off
        wake_info_sensor wake_info_solar wake_info_wake_action wake_info_claim wake_info_slide unconfirmed_image_boot)
    add_test(NAME esp32_main_loop_${loop_test} COMMAND od_esp32_main_loop_test ${loop_test})
endforeach()
foreach(loop_test IN ITEMS solar solar_after_client usb)
    add_test(NAME esp32_main_loop_${loop_test} COMMAND od_esp32_main_loop_test ${loop_test})
endforeach()
add_test(NAME esp32_main_loop_advertise_before_draw COMMAND od_esp32_main_loop_test advertise_before_draw)
# The same loop on a board that sleeps between its adverts.
get_target_property(main_loop_sources od_esp32_main_loop_test SOURCES)
add_executable(od_esp32_light_sleep_loop_test ${main_loop_sources})
foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
    get_target_property(value od_esp32_main_loop_test ${property})
    set_property(TARGET od_esp32_light_sleep_loop_test PROPERTY ${property} ${value})
endforeach()
target_compile_definitions(od_esp32_light_sleep_loop_test PRIVATE CONFIG_IDF_TARGET_ESP32S3=1
    CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1 CONFIG_ESP_CONSOLE_USB_CDC=1)
foreach(loop_test IN ITEMS light_sleep touch_after_deep_sleep sleep_switched_off refresh host_at_expiry solar solar_after_client usb
        wake_info_sensor wake_info_solar wake_info_wake_action wake_info_claim wake_info_slide low_battery_usb)
    add_test(NAME esp32_light_sleep_loop_${loop_test} COMMAND od_esp32_light_sleep_loop_test ${loop_test})
endforeach()

# esp32_it8951: targets/esp32-idf/src/display_it8951.cpp on host fakes of the ESP-IDF calls it
# makes (fake_esp32/). Panel geometry changes between transfers must never write past an
# allocation, and a failed init must switch the panel supplies off. fake_esp32's IT8951 model
# checks the record of the glass: found by the first refresh, rebuilt by load-state and by a
# partial's old plane, lost with the supply.
add_executable(od_esp32_it8951_test esp32_it8951_test.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/display_it8951.cpp
    ../../targets/esp32-idf/src/display_native.cpp
    ../../targets/esp32-idf/src/od_controller_esp.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_it8951_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/fake_esp32
    ../../targets/esp32-idf/src
    ../../targets/esp32-idf/hal
    ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_it8951_test PRIVATE
    -ffunction-sections -fdata-sections
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
target_link_options(od_esp32_it8951_test PRIVATE -Wl,--gc-sections)
add_test(NAME esp32_it8951 COMMAND od_esp32_it8951_test)

add_executable(od_esp32_ble_security_test esp32_ble_security_test.cpp
    ../../targets/esp32-idf/src/ble_security.cpp
    ../../targets/esp32-idf/hal/od_hal_radio.cpp
    ../../targets/esp32-idf/src/od_rxq_app.cpp od_log_test_stub.c)
target_include_directories(od_esp32_ble_security_test PRIVATE
    ../../targets/esp32-idf/ble ../../targets/esp32-idf/src ${OD_SHARED_INCLUDE_DIRS})
target_link_libraries(od_esp32_ble_security_test PRIVATE Threads::Threads)
add_test(NAME esp32_ble_security COMMAND od_esp32_ble_security_test)

# bbepBackupPlane() is tested as it stands in the library, whose other functions are faked.
set(fastepd_library ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/FastEPD/src/FastEPD.inl)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${fastepd_library})
file(READ ${fastepd_library} fastepd_library_source)
string(REGEX MATCH "void bbepBackupPlane[(][^\n]*\n[{](\n([ \t#][^\n]*)?)*\n[}]"
    fastepd_backup "${fastepd_library_source}")
if(NOT fastepd_backup)
    message(FATAL_ERROR "esp32_fastepd could not extract bbepBackupPlane() from ${fastepd_library}")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/fastepd_backup.inc CONTENT "${fastepd_backup}\n")
add_executable(od_esp32_fastepd_test esp32_fastepd_test.cpp
    fake_fastepd/fake_fastepd.cpp fake_esp32/fake_esp32.c
    ../../targets/esp32-idf/src/display_fastepd.cpp
    ../../targets/esp32-idf/src/display_native.cpp
    ../../targets/esp32-idf/src/native_setup.cpp
    ../../targets/esp32-idf/src/display_it8951.cpp
    od_log_test_stub.c)
target_include_directories(od_esp32_fastepd_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/fake_fastepd
    ${CMAKE_CURRENT_LIST_DIR}/fake_esp32
    ../../third_party/FastEPD/src
    ../../targets/esp32-idf/src
    ../../targets/esp32-idf/hal
    ../../shared/core
    ../../shared/hal
    ../../shared/protocol)
target_compile_definitions(od_esp32_fastepd_test PRIVATE OPENDISPLAY_FASTEPD=1
    OD_CAP_ACTION=1 OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1)
target_compile_options(od_esp32_fastepd_test PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
add_test(NAME esp32_fastepd COMMAND od_esp32_fastepd_test)

# Advertising after an error of the radio, on the target's NimBLE file and transport.
add_executable(od_esp32_adv_retry_test esp32_adv_retry_test.cpp
    ../../targets/esp32-idf/ble/od_ble_nimble.cpp
    ../../targets/esp32-idf/src/ble_transport_esp32.cpp
    ../../targets/esp32-idf/src/link_owner.cpp
    ../../shared/core/od_adv_control.c od_log_test_stub.c)
target_include_directories(od_esp32_adv_retry_test PRIVATE
    fake_nimble fake_esp fake_esp32 ../../targets/esp32-idf/ble ../../targets/esp32-idf/src
    ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_adv_retry_test PRIVATE -Wno-missing-field-initializers -include stdio.h)
add_test(NAME esp32_adv_retry COMMAND od_esp32_adv_retry_test)

# The fast advertising window after a press, on the target's NimBLE file and transport.
add_executable(od_esp32_adv_boost_test esp32_adv_boost_test.cpp
    ../../targets/esp32-idf/ble/od_ble_nimble.cpp
    ../../targets/esp32-idf/src/ble_transport_esp32.cpp
    ../../targets/esp32-idf/src/link_owner.cpp
    ../../shared/core/od_adv_control.c od_log_test_stub.c)
target_include_directories(od_esp32_adv_boost_test PRIVATE
    fake_nimble fake_esp fake_esp32 ../../targets/esp32-idf/ble ../../targets/esp32-idf/src
    ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_adv_boost_test PRIVATE -Wno-missing-field-initializers -include stdio.h)
add_test(NAME esp32_adv_boost COMMAND od_esp32_adv_boost_test)

# Which of NimBLE's connect events are a connection, on the same files.
add_executable(od_esp32_ble_connect_test esp32_ble_connect_test.cpp
    ../../targets/esp32-idf/ble/od_ble_nimble.cpp
    ../../targets/esp32-idf/src/ble_transport_esp32.cpp
    ../../targets/esp32-idf/src/link_owner.cpp
    ../../shared/core/od_adv_control.c od_log_test_stub.c)
target_include_directories(od_esp32_ble_connect_test PRIVATE
    fake_nimble fake_esp fake_esp32 ../../targets/esp32-idf/ble ../../targets/esp32-idf/src
    ../../targets/esp32-idf/hal ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_esp32_ble_connect_test PRIVATE -Wno-missing-field-initializers -include stdio.h)
add_test(NAME esp32_ble_connect COMMAND od_esp32_ble_connect_test)

# nordic_adv_watch: H2 -- a Nordic advertiser that stays down (latched od_adv_control fault, or
# wanted and not running with nobody connected) resets after a bound; transients never do.
add_executable(od_nordic_adv_watch_test nordic_adv_watch_test.c
    ../../targets/nordic-zephyr/src/od_adv_watch.c)
target_include_directories(od_nordic_adv_watch_test PRIVATE
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
add_test(NAME nordic_adv_watch COMMAND od_nordic_adv_watch_test)

# nordic_device_name: the name a host reads over the connection, with the name taken from the event layer
# and the link options from the build.
set(nordic_cmake ${CMAKE_CURRENT_SOURCE_DIR}/../../targets/nordic-zephyr/zephyr/CMakeLists.txt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${nordic_cmake})
file(STRINGS ${nordic_cmake} nordic_wraps REGEX "^zephyr_ld_options[(]-Wl,--wrap=")
list(TRANSFORM nordic_wraps REPLACE "^zephyr_ld_options[(](.*)[)]$" "\\1")
string(REGEX MATCH "#define OD_NAME_PREFIX[^\n]*\n" nordic_name_prefix "${nordic_ble_source}")
string(REGEX MATCH "\nstatic void compute_device_name[(]void[)]\n[{]\n(\t[^\n]*\n|\n)*[}]\n"
    nordic_name "${nordic_ble_source}")
string(REGEX MATCH "\n[^\n]*__wrap_bt_get_name[(]void[)]\n[{]\n(\t[^\n]*\n)*[}]\n"
    nordic_name_wrap "${nordic_ble_source}")
if(NOT nordic_name_prefix OR NOT nordic_name)
    message(FATAL_ERROR "nordic_device_name could not extract the name from ${nordic_ble}")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/nordic_device_name.inc CONTENT
    "${nordic_name_prefix}${nordic_name}${nordic_name_wrap}")
add_executable(od_nordic_device_name_test nordic_device_name_test.c nordic_device_name_stub.c)
target_include_directories(od_nordic_device_name_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} ${OD_SHARED_INCLUDE_DIRS})
target_link_options(od_nordic_device_name_test PRIVATE ${nordic_wraps})
add_test(NAME nordic_device_name COMMAND od_nordic_device_name_test)

# nordic_smp_lock: H3 (b) -- an ENTER_DFU unlock of SMP lasts one session: it ends when the link
# opened after the unlock closes, or when none opens in time, and never cuts an open session.
add_executable(od_nordic_smp_lock_test nordic_smp_lock_test.c
    ../../targets/nordic-zephyr/src/od_smp_lock.c)
target_include_directories(od_nordic_smp_lock_test PRIVATE ../../targets/nordic-zephyr/src)
add_test(NAME nordic_smp_lock COMMAND od_nordic_smp_lock_test)

# nordic_button: presses that begin and end while the Nordic main loop sleeps or is busy, a
# bouncing contact, a claim, and a pin without an interrupt.
add_executable(od_nordic_button_test nordic_button_test.c od_log_test_stub.c
    ../../targets/nordic-zephyr/src/opendisplay_button.c)
target_include_directories(od_nordic_button_test PRIVATE fake_zephyr
    ../../targets/nordic-zephyr/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_nordic_button_test PRIVATE
    OD_EPD_WITH_ASYNC=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1)
target_compile_options(od_nordic_button_test PRIVATE
    $<IF:$<C_COMPILER_ID:GNU>,-Wno-discarded-qualifiers,-Wno-incompatible-pointer-types-discards-qualifiers>)
add_test(NAME nordic_button COMMAND od_nordic_button_test)

add_executable(od_esp32_sd_latch_test
    esp32_sd_latch_test.cpp od_log_test_stub.c
    ../../targets/esp32-idf/hal/od_hal_gpio.c
    ../../targets/esp32-idf/src/od_sd_removal_latch.cpp)
target_include_directories(od_esp32_sd_latch_test PRIVATE
    fake_esp32_sd_latch fake_esp32
    ../../targets/esp32-idf/hal ../../targets/esp32-idf/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_sd_latch_test PRIVATE OD_SD_TRANSACTION_GUARD=1)
target_link_libraries(od_esp32_sd_latch_test PRIVATE Threads::Threads)
add_test(NAME esp32_sd_latch COMMAND od_esp32_sd_latch_test)
add_test(NAME esp32_sd_latch_foreign_service COMMAND od_esp32_sd_latch_test foreign-service)

add_executable(od_esp32_sd_power_cut_test
    esp32_sd_power_cut_test.cpp od_log_test_stub.c
    ../../targets/esp32-idf/src/power_latch.cpp)
target_include_directories(od_esp32_sd_power_cut_test PRIVATE fake_esp32
    ../../targets/esp32-idf/hal ../../targets/esp32-idf/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_sd_power_cut_test PRIVATE OD_SD_TRANSACTION_GUARD=1)
add_test(NAME esp32_sd_power_cut COMMAND od_esp32_sd_power_cut_test)
add_executable(od_esp32_sd_power_cut_ordered_test
    esp32_sd_power_cut_test.cpp od_log_test_stub.c
    ../../targets/esp32-idf/src/power_latch.cpp)
target_include_directories(od_esp32_sd_power_cut_ordered_test PRIVATE fake_esp32
    ../../targets/esp32-idf/hal ../../targets/esp32-idf/src ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_esp32_sd_power_cut_ordered_test PRIVATE OD_SD_TRANSACTION_GUARD=1
    OD_SLIDE_TIMING=1 OD_LOG_LEVEL=OD_LOG_DEBUG
    OD_ESP32_STORE_COEXISTENCE=1 OD_STORE_REGISTRY=1 OD_STORE_REGISTRY_SD=1 OD_CAP_STORE_INVENTORY=1
    OD_CAP_STORE_DISPLAY=1 OD_STORE_SLIDESHOW=1 OD_STORE_ORDERED_NAV=1 OD_CAP_ACTION=1 OD_CAP_IMGSTORE=1
    OD_CAP_SLIDESHOW=1)
add_test(NAME esp32_sd_power_cut_ordered COMMAND od_esp32_sd_power_cut_ordered_test)

include(compat/tests.cmake)
